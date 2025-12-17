#!/usr/bin/env bash
set -euo pipefail

# Build and install RecvDemo
cd ~/casper_env__47dr/400GbE_Demo/RoCEv2/build

echo "Building RecvDemo..."
make -j$(nproc)

echo "Installing RecvDemo..."
sudo make install

echo "Updating library cache..."
sudo ldconfig

echo "Build and install completed successfully!"

