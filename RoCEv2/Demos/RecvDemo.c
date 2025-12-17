#define _GNU_SOURCE  // enable GNU extensions for CPU affinity APIs
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <sys/time.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <infiniband/verbs.h>

#include "cuda.h"
#include "cuda_runtime.h"

#include "ibv_utils.h"
#include "pkt_gen.h"
#include "utils.h"

typedef struct {
    uint8_t  *data;         // buffer for packet payloads
    uint32_t *pkt_lens;     // per-packet length
    uint32_t  pkt_capacity; // max packets per chunk (io_batch_pkts)
    uint32_t  pkt_count;    // number of valid packets in this chunk
    size_t    len;          // total bytes used in data
    int       state;        // 0 = free, 1 = ready to write, 2 = being written (internal)
} io_chunk_t;

typedef struct {
    FILE    *fp;
    char     base_path[512];
    char     current_filename[512];
    uint32_t pkts_per_file;          // repurposed: number of IO chunks per file
    uint32_t pkts_written_in_file;   // repurposed: number of IO chunks written in current file
    uint32_t file_index;

    io_chunk_t *chunks;
    uint32_t    num_chunks;
    size_t      chunk_buf_size;

    uint32_t produce_idx;
    uint32_t consume_idx;
    int      stop;

    pthread_mutex_t mtx;
    pthread_cond_t  cond_has_data;
    pthread_cond_t  cond_has_space;

    int io_core; // -1 means no pin

    uint8_t *file_buf;       // optional user-provided buffer for setvbuf
    size_t   file_buf_size;  // size in bytes of file_buf
} io_thread_ctx_t;

static void *io_thread_func(void *arg);
static int  io_ctx_init(io_thread_ctx_t *ctx, const struct recv_args *args);
static void io_ctx_destroy(io_thread_ctx_t *ctx);
static int  io_enqueue_packet(io_thread_ctx_t *ctx,
                              const void *pkt_buf,
                              uint32_t pkt_len,
                              uint8_t use_gpu);
static void io_submit_completions(io_thread_ctx_t *ctx,
                                  struct ibv_utils_res *ibv_res,
                                  void *buf,
                                  int msgs_completed,
                                  uint8_t use_gpu);

/*
Generate filename with index for file rotation
*/
static void generate_filename(const char *base_path, uint32_t index, char *filename, size_t filename_size)
{
    char dir[256] = "";
    char base[256] = "";
    char ext[32] = ".bin";
    
    const char *last_slash = strrchr(base_path, '/');
    const char *last_backslash = strrchr(base_path, '\\');
    const char *last_sep = (last_slash > last_backslash) ? last_slash : last_backslash;
    
    if (last_sep) {
        int dir_len = last_sep - base_path + 1;
        strncpy(dir, base_path, dir_len);
        dir[dir_len] = '\0';
        strcpy(base, last_sep + 1);
    } else {
        strcpy(base, base_path);
    }
    
    // Extract extension
    char *dot = strrchr(base, '.');
    if (dot) {
        *dot = '\0';
        strcpy(ext, dot + 1);
    }
    
    snprintf(filename, filename_size, "%s%s_%04u.%s", dir, base, index, ext);
}

/*
IO thread context helpers
*/
static int io_ctx_init(io_thread_ctx_t *ctx, const struct recv_args *args)
{
    memset(ctx, 0, sizeof(*ctx));
    if (!args->save_file) {
        return -1;
    }
    strncpy(ctx->base_path, args->save_file, sizeof(ctx->base_path) - 1);
    ctx->pkts_per_file = args->pkts_per_file;
    ctx->pkts_written_in_file = 0;
    ctx->file_index = 0;

    ctx->num_chunks = args->io_num_chunks > 0 ? args->io_num_chunks : 8;
    uint32_t batch_pkts = args->io_batch_pkts > 0 ? args->io_batch_pkts : 4096;
    ctx->chunk_buf_size = (size_t)PKT_LEN * batch_pkts;
    ctx->io_core = args->io_core;

    ctx->chunks = (io_chunk_t *)calloc(ctx->num_chunks, sizeof(io_chunk_t));
    if (!ctx->chunks) {
        printf("Failed to allocate IO chunks.\n");
        return -1;
    }
    for (uint32_t i = 0; i < ctx->num_chunks; ++i) {
        ctx->chunks[i].data = (uint8_t *)malloc(ctx->chunk_buf_size);
        ctx->chunks[i].pkt_lens = (uint32_t *)malloc(batch_pkts * sizeof(uint32_t));
        ctx->chunks[i].pkt_capacity = batch_pkts;
        ctx->chunks[i].pkt_count = 0;
        ctx->chunks[i].len = 0;
        ctx->chunks[i].state = 0;
        if (!ctx->chunks[i].data || !ctx->chunks[i].pkt_lens) {
            printf("Failed to allocate IO chunk buffers.\n");
            return -1;
        }
    }

    pthread_mutex_init(&ctx->mtx, NULL);
    pthread_cond_init(&ctx->cond_has_data, NULL);
    pthread_cond_init(&ctx->cond_has_space, NULL);

    generate_filename(ctx->base_path, ctx->file_index,
                      ctx->current_filename, sizeof(ctx->current_filename));
    ctx->fp = fopen(ctx->current_filename, "wb");
    if (!ctx->fp) {
        printf("Failed to open save file: %s\n", ctx->current_filename);
        return -1;
    }

    // optional large buffered IO for this FILE*
    ctx->file_buf = NULL;
    ctx->file_buf_size = 0;
    if (args->io_buf_mb > 0) {
        ctx->file_buf_size = (size_t)args->io_buf_mb * 1024 * 1024;
        ctx->file_buf = (uint8_t *)malloc(ctx->file_buf_size);
        if (!ctx->file_buf) {
            printf("Failed to allocate IO buffer (%u MB) for setvbuf, using default stdio buffer.\n",
                   args->io_buf_mb);
            ctx->file_buf_size = 0;
        } else {
            if (setvbuf(ctx->fp, (char *)ctx->file_buf, _IOFBF, ctx->file_buf_size) != 0) {
                printf("setvbuf failed, falling back to default stdio buffer.\n");
            } else {
                printf("Using custom IO buffer: %zu bytes.\n", ctx->file_buf_size);
            }
        }
    }

    printf("Open save file successfully: %s (chunks_per_file: %u)\n",
           ctx->current_filename, ctx->pkts_per_file);
    return 0;
}

static void io_ctx_destroy(io_thread_ctx_t *ctx)
{
    if (!ctx) return;
    if (ctx->fp) {
        fclose(ctx->fp);
        ctx->fp = NULL;
    }
    if (ctx->chunks) {
        for (uint32_t i = 0; i < ctx->num_chunks; ++i) {
            free(ctx->chunks[i].data);
            free(ctx->chunks[i].pkt_lens);
        }
        free(ctx->chunks);
    }
    if (ctx->file_buf) {
        free(ctx->file_buf);
        ctx->file_buf = NULL;
        ctx->file_buf_size = 0;
    }
    pthread_mutex_destroy(&ctx->mtx);
    pthread_cond_destroy(&ctx->cond_has_data);
    pthread_cond_destroy(&ctx->cond_has_space);
}

static int io_enqueue_packet(io_thread_ctx_t *ctx,
                             const void *pkt_buf,
                             uint32_t pkt_len,
                             uint8_t use_gpu)
{
    if (!ctx || !ctx->fp) return -1;

    pthread_mutex_lock(&ctx->mtx);
    while (1) {
        io_chunk_t *chunk = &ctx->chunks[ctx->produce_idx];
        // Wait for free chunk if current is still in use
        while (chunk->state != 0) {
            pthread_cond_wait(&ctx->cond_has_space, &ctx->mtx);
            chunk = &ctx->chunks[ctx->produce_idx];
        }

        // If current chunk is full for packets or bytes, mark it ready and move to next
        if (chunk->pkt_count == chunk->pkt_capacity ||
            chunk->len + pkt_len > ctx->chunk_buf_size) {
            if (chunk->pkt_count > 0) {
                chunk->state = 1; // ready to write
                pthread_cond_signal(&ctx->cond_has_data);
                ctx->produce_idx = (ctx->produce_idx + 1) % ctx->num_chunks;
                continue; // re-evaluate with new chunk
            }
        }

        // Now we have a free chunk with enough space
        if (chunk->len + pkt_len > ctx->chunk_buf_size) {
            // should not happen because chunk->pkt_count == 0 here
            pthread_mutex_unlock(&ctx->mtx);
            return -1;
        }

        uint8_t *dst = chunk->data + chunk->len;
        if (use_gpu) {
            cudaMemcpy(dst, pkt_buf, pkt_len, cudaMemcpyDeviceToHost);
        } else {
            memcpy(dst, pkt_buf, pkt_len);
        }
        chunk->pkt_lens[chunk->pkt_count] = pkt_len;
        chunk->pkt_count++;
        chunk->len += pkt_len;
        break;
    }
    pthread_mutex_unlock(&ctx->mtx);
    return 0;
}

static void *io_thread_func(void *arg)
{
    io_thread_ctx_t *ctx = (io_thread_ctx_t *)arg;
    while (1) {
        pthread_mutex_lock(&ctx->mtx);
        io_chunk_t *chunk = &ctx->chunks[ctx->consume_idx];
        while (chunk->state != 1 && !ctx->stop) {
            pthread_cond_wait(&ctx->cond_has_data, &ctx->mtx);
            chunk = &ctx->chunks[ctx->consume_idx];
        }
        if (ctx->stop && chunk->state != 1) {
            pthread_mutex_unlock(&ctx->mtx);
            break;
        }
        // Mark as being written
        chunk->state = 2;
        uint32_t pkt_count = chunk->pkt_count;
        size_t   len       = chunk->len;
        pthread_mutex_unlock(&ctx->mtx);

        // Write this chunk as a single contiguous block with file rotation by chunk count
        (void)pkt_count; // pkt_count is not needed for contiguous chunk writes

        if (ctx->pkts_per_file > 0 && ctx->pkts_written_in_file >= ctx->pkts_per_file) {
            // rotate file by chunk count
            fflush(ctx->fp);
            fclose(ctx->fp);
            printf("File %s closed. Saved %u chunks.\n",
                   ctx->current_filename, ctx->pkts_written_in_file);
            ctx->file_index++;
            generate_filename(ctx->base_path, ctx->file_index,
                              ctx->current_filename, sizeof(ctx->current_filename));
            ctx->fp = fopen(ctx->current_filename, "wb");
            if (!ctx->fp) {
                printf("Failed to open save file: %s\n", ctx->current_filename);
                // In case of error, stop writer
                pthread_mutex_lock(&ctx->mtx);
                ctx->stop = 1;
                pthread_mutex_unlock(&ctx->mtx);
                return NULL;
            }
            // re-apply custom buffer to new FILE* if available
            if (ctx->file_buf && ctx->file_buf_size > 0) {
                if (setvbuf(ctx->fp, (char *)ctx->file_buf, _IOFBF, ctx->file_buf_size) != 0) {
                    printf("setvbuf failed on rotated file, using default stdio buffer.\n");
                }
            }
            printf("Open save file successfully: %s\n", ctx->current_filename);
            ctx->pkts_written_in_file = 0;
        }

        size_t written = fwrite(chunk->data, 1, len, ctx->fp);
        if (written != len) {
            printf("Warning: fwrite wrote %zu bytes, expected %zu bytes.\n", written, len);
        }
        ctx->pkts_written_in_file++;

        // Mark chunk as free again
        pthread_mutex_lock(&ctx->mtx);
        chunk->state = 0;
        chunk->len = 0;
        chunk->pkt_count = 0;
        ctx->consume_idx = (ctx->consume_idx + 1) % ctx->num_chunks;
        pthread_cond_signal(&ctx->cond_has_space);
        pthread_mutex_unlock(&ctx->mtx);
    }
    // Final flush and close
    if (ctx->fp) {
        fflush(ctx->fp);
        fclose(ctx->fp);
        printf("Save file closed: %s (saved %u chunks, total %u files)\n",
               ctx->current_filename, ctx->pkts_written_in_file, ctx->file_index + 1);
        ctx->fp = NULL;
    }
    return NULL;
}

static void io_submit_completions(io_thread_ctx_t *ctx,
                                  struct ibv_utils_res *ibv_res,
                                  void *buf,
                                  int msgs_completed,
                                  uint8_t use_gpu)
{
    if (!ctx) return;
    for (int i = 0; i < msgs_completed; ++i) {
        uint64_t wr_id   = ibv_res->wc[i].wr_id;
        uint32_t pkt_len = ibv_res->wc[i].byte_len;
        void *pkt_buf    = (uint8_t *)buf + wr_id * PKT_LEN;
        io_enqueue_packet(ctx, pkt_buf, pkt_len, use_gpu);
    }
}

/*
Print out help information.
*/
void print_recv_helper()
{
    printf("Usage:\n");
    printf("    RecvDemo     Receiver Demo at 400Gbps\n\n");
    printf("Options:\n");
    printf("    -d, NIC dev number. '0' means mlx5_0.\n");
    printf("    --nsge, number of sge. By default, nsge = 1.\n");
    printf("    --smac, source MAC address.\n");
    printf("    --dmac, destination MAC address.\n");
    printf("    --sip, source IP address.\n");
    printf("    --dip, destination IP address.\n");
    printf("    --sport, source port number.\n");
    printf("    --dport, destination port number.\n");
    printf("    --gpu, allocate memory on GPU. the memory is allocated on the host by default.\n");
    printf("    --recv-wr, number of recv work requests (CQ depth). Default 512.\n");
    printf("    --disable-recv, disable recv.\n");
    printf("    --save, save received packets to file.\n");
    printf("    --pkts-per-file, number of IO chunks per file for rotation (default: 2500000).\n");
    printf("    --io-batch, packets per IO batch for fwrite (default: 4096).\n");
    printf("    --io-chunks, number of IO chunks (writer buffers).\n");
    printf("    --io-core, CPU core for IO thread (-1 means no pin).\n");
    printf("    --io-buf-mb, IO buffer size in MB for setvbuf (default: 0, use stdio default).\n");
    printf("    --help, -h,  print out the helper information.\n");
}


int main(int argc, char *argv[]){

    int num_dev = 0;
    uint64_t ns_elapsed;
    struct timespec ts_start;
    struct timespec ts_now;
    int total_recv =0;
    int total_recv_pre=0;
    int msgs_completed=0;
    float bandwidth=0.000f;
    struct recv_args args;
    init_recv_args(&args);
    parse_recv_args(&args, argc, argv);
    if(args.help_info)
    {
        print_recv_helper();
        return 0;
    }
    print_recv_info(&args);
    
    struct ibv_utils_res ibv_res;
    memset(&ibv_res, 0, sizeof(struct ibv_utils_res));
    // get values from args
    ibv_res.recv_nsge = args.nsge;
    ibv_res.send_nsge = args.nsge;
    printf("Start to recv...\n");
    // get ib device list
    num_dev = get_ib_devices();
    printf("The number of ib devices is %d.\n", num_dev);
    // open ib device by id
    int ret = 0;
    ret = open_ib_device(args.device_id, &ibv_res);
    if (ret < 0) {
        printf("Failed to open IB device.\n");
        return -1;
    }
    printf("Open IB device successfully.\n");

    // only implement recv here
    ret = create_ib_res(&ibv_res, 0, args.recv_wr_num);
    if (ret < 0) {
        printf("Failed to create ib resources.\n");
        return -2;
    }
    else
    {
        printf("Create IB resources successfully.\n");
    }

    // init ib resources
    ret = init_ib_res(&ibv_res);
    if (ret < 0) {
        printf("Failed to init ib resources.\n");
        return -3;
    }
    else
    {
        printf("Init IB resources successfully.\n");
    }

    // register memory;
    void *buf;
    uint32_t buf_size = PKT_LEN * args.recv_wr_num * ibv_res.recv_nsge;
    if (args.use_gpu) {
        int state;
        unsigned int flag = 1;
        printf("Allocate memory on GPU.\n");
        cudaSetDevice(args.gpu_id);
        state = cudaMalloc((void **) &buf, buf_size);
        if(state == 0)
            printf("Allocate GPU memory successfully!\n");
        else
        {
            printf("Failed to allocate GPU memory.\n");
            exit(1);
        }
        state = cuPointerSetAttribute(&flag, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, (uintptr_t)buf);
        if(state == 0)
            printf("Pinned GPU memory successfully!\n");
        else
        {
            printf("Failed to pin GPU memory.\n");
            exit(1);
        }
    }
    else
    {
        printf("Allocate memory on host.\n");
        buf = malloc(buf_size);
        if (buf == NULL) {
            printf("Failed to allocate memory.\n");
            return -4;
        }
        else
        {
            printf("Allocate memory successfully.\n");
        }
    }
    
    
    ret = register_memory(&ibv_res, buf, buf_size, PKT_LEN);
    if (ret < 0) {
        printf("Failed to register memory.\n");
        return -4;
    }
    else
    {
        printf("Register memory successfully.\n");
    }

    // create flow
    ret = create_flow(&ibv_res, (struct ibv_pkt_info *)&args.pkt_info);
    if (ret < 0) {
        printf("Failed to create flow.\n");
        return -5;
    }
    else
    {
        printf("Create flow successfully.\n");
    }

    // IO thread context (for file saving)
    io_thread_ctx_t io_ctx;
    memset(&io_ctx, 0, sizeof(io_ctx));
    pthread_t io_thread;
    int use_io_thread = 0;
    if (args.save_file) {
        if (io_ctx_init(&io_ctx, &args) == 0) {
            use_io_thread = 1;
            pthread_create(&io_thread, NULL, io_thread_func, &io_ctx);
#ifdef CPU_SET
            if (io_ctx.io_core >= 0) {
                cpu_set_t cpuset;
                CPU_ZERO(&cpuset);
                CPU_SET(io_ctx.io_core, &cpuset);
                int rc = pthread_setaffinity_np(io_thread, sizeof(cpu_set_t), &cpuset);
                if (rc == 0)
                    printf("Pinned IO thread to core %d\n", io_ctx.io_core);
                else
                    printf("Failed to pin IO thread to core %d (rc=%d)\n", io_ctx.io_core, rc);
            }
#else
            if (io_ctx.io_core >= 0) {
                printf("CPU affinity APIs not available; ignore io_core=%d\n", io_ctx.io_core);
            }
#endif
        } else {
            printf("Failed to initialize IO context. Continue without saving.\n");
        }
    }

    // recv
    while (1) {
        clock_gettime(CLOCK_MONOTONIC_RAW, &ts_now);
		ns_elapsed = ELAPSED_NS(ts_start, ts_now);
		if(ns_elapsed > UPDATE_MS * 1000 * 1000)
		{
			ts_start = ts_now;
			if(total_recv != total_recv_pre)
			{
                bandwidth = MEASURE_BANDWIDTH((total_recv - total_recv_pre) * PKT_LEN, ns_elapsed);
                total_recv_pre = total_recv;
				printf("dev %d total_recv: %-10d Bandwidth: %6.3f Gbps\n",
                       args.device_id, total_recv, bandwidth);
			}
		}
        if(args.disable_recv == 0)msgs_completed = ib_recv(&ibv_res);
        if (msgs_completed < 0) {
            printf("Failed to recv.\n");
            // On error, stop IO thread gracefully if running
            if (use_io_thread) {
                pthread_mutex_lock(&io_ctx.mtx);
                io_ctx.stop = 1;
                pthread_cond_broadcast(&io_ctx.cond_has_data);
                pthread_mutex_unlock(&io_ctx.mtx);
                pthread_join(io_thread, NULL);
                io_ctx_destroy(&io_ctx);
            }
            if(args.use_gpu)
                cudaFree(buf);
            else
                free(buf);
            free_recv_args(&args);
            destroy_ib_res(&ibv_res);
            close_ib_device(&ibv_res);
            return -6;
        }
        
        // submit received packets to IO thread for saving
        if (use_io_thread && msgs_completed > 0) {
            io_submit_completions(&io_ctx, &ibv_res, buf, msgs_completed, args.use_gpu);
        }
        
        total_recv += msgs_completed;
    }
    // stop IO thread and cleanup
    if (use_io_thread) {
        pthread_mutex_lock(&io_ctx.mtx);
        io_ctx.stop = 1;
        pthread_cond_broadcast(&io_ctx.cond_has_data);
        pthread_mutex_unlock(&io_ctx.mtx);
        pthread_join(io_thread, NULL);
        io_ctx_destroy(&io_ctx);
    }
    
    if(args.use_gpu)
        cudaFree(buf);
    else
        free(buf);   // 把原来的 cudaFreeHost(buf); 注释掉
    
    free_recv_args(&args);
    destroy_ib_res(&ibv_res);
    close_ib_device(&ibv_res);
    return 0;
}
