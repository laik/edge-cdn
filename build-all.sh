#!/bin/bash

# Build script demonstrating all build methods

echo "=== Edge Proxy Build Script ==="
echo

# Function to check if a command exists
command_exists() {
    command -v "$1" >/dev/null 2>&1
}

# Check which build tools are available
echo "Checking available build tools..."
HAS_CMAKE=false
HAS_DOCKER=false

if command_exists cmake; then
    HAS_CMAKE=true
    echo "  ✓ CMake available"
else
    echo "  ✗ CMake not available"
fi

if command_exists docker; then
    HAS_DOCKER=true
    echo "  ✓ Docker available"
else
    echo "  ✗ Docker not available"
fi

echo

# Method 1: Direct GCC compilation (platform-specific)
echo "1. Building with GCC (platform-specific)..."
if [[ "$OSTYPE" == "darwin"* ]]; then
    # macOS with Homebrew OpenSSL
    if [ -d "/opt/homebrew/opt/openssl@3" ]; then
        echo "   Building on macOS with Homebrew OpenSSL..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto -I/opt/homebrew/opt/openssl@3/include -L/opt/homebrew/opt/openssl@3/lib
    elif [ -d "/usr/local/opt/openssl@3" ]; then
        echo "   Building on macOS with Homebrew OpenSSL (Intel)..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto -I/usr/local/opt/openssl@3/include -L/usr/local/opt/openssl@3/lib
    else
        echo "   Building on macOS (assuming system OpenSSL)..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto
    fi
else
    # Linux and others
    echo "   Building on Linux/other..."
    gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto
fi

if [ $? -eq 0 ]; then
    echo "   ✓ GCC build successful!"
else
    echo "   ✗ GCC build failed!"
fi

echo

# Method 2: CMake build (if available)
if [ "$HAS_CMAKE" = true ]; then
    echo "2. Building with CMake (cross-platform)..."
    rm -rf cmake-build
    mkdir cmake-build
    cd cmake-build
    cmake ..
    make
    if [ $? -eq 0 ]; then
        echo "   ✓ CMake build successful!"
    else
        echo "   ✗ CMake build failed!"
    fi
    cd ..
else
    echo "2. Skipping CMake build (CMake not available)"
fi

echo

# Method 3: Docker build (if available)
if [ "$HAS_DOCKER" = true ]; then
    echo "3. Building Docker image..."
    docker build -f Dockerfile.simple -t edge-proxy .
    if [ $? -eq 0 ]; then
        echo "   ✓ Docker build successful!"
    else
        echo "   ✗ Docker build failed!"
    fi
else
    echo "3. Skipping Docker build (Docker not available)"
fi

echo
echo "=== Build Summary ==="
ls -la edge-proxy 2>/dev/null && echo "  ✓ Direct GCC build: edge-proxy executable created"
ls -la cmake-build/edge-proxy 2>/dev/null && echo "  ✓ CMake build: cmake-build/edge-proxy executable created"
docker images | grep edge-proxy >/dev/null && echo "  ✓ Docker build: edge-proxy image created"

echo
echo "Build completed!"