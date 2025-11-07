#!/bin/bash

# Build script for edge-proxy

# Detect OS and set appropriate flags
if [[ "$OSTYPE" == "darwin"* ]]; then
    # macOS with Homebrew OpenSSL
    if [ -d "/opt/homebrew/opt/openssl@3" ]; then
        echo "Building on macOS with Homebrew OpenSSL..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto -I/opt/homebrew/opt/openssl@3/include -L/opt/homebrew/opt/openssl@3/lib
    elif [ -d "/usr/local/opt/openssl@3" ]; then
        echo "Building on macOS with Homebrew OpenSSL (Intel)..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto -I/usr/local/opt/openssl@3/include -L/usr/local/opt/openssl@3/lib
    else
        echo "Building on macOS (assuming system OpenSSL)..."
        gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto
    fi
else
    # Linux and others
    echo "Building on Linux/other..."
    gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto
fi

if [ $? -eq 0 ]; then
    echo "Build successful!"
    ls -la edge-proxy
else
    echo "Build failed!"
    exit 1
fi