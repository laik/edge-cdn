# Edge CDN Proxy

A simple CDN edge proxy with caching capabilities.

## Features

- URL-based upstream routing
- LRU cache eviction based on item count and size
- Per-key in-progress de-duplication to avoid thundering herd
- File-based cache storage with atomic writes

## Building

### Method 1: Direct GCC compilation (platform-specific)

On Linux:
```bash
gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto
```

On macOS with Homebrew OpenSSL:
```bash
gcc -O2 -Wall edge-proxy.c -o edge-proxy -lpthread -lcrypto -I/opt/homebrew/opt/openssl@3/include -L/opt/homebrew/opt/openssl@3/lib
```

### Method 2: CMake (cross-platform)

```bash
mkdir build && cd build
cmake ..
make
```

### Method 3: Docker

```bash
# Using the simple Dockerfile
docker build -f Dockerfile.simple -t edge-proxy .

# Using the full-featured Dockerfile
docker build -t edge-proxy .
```

### Method 4: Using the build script

```bash
./build-all.sh
```

## Running

```bash
./edge-proxy listen_address listen_port [--max-items N] [--max-bytes SIZE]
```

Example:
```bash
./edge-proxy 0.0.0.0 8080 --max-items 50000 --max-bytes 10G
```

## Testing

Using curl:
```bash
curl -v "http://127.0.0.1:8080/http://example.com/"
```

Or use the test script:
```bash
./test.sh
```

## Configuration

- `--max-items`: Maximum number of cached items (default: 50000)
- `--max-bytes`: Maximum cache size with K/M/G suffixes (default: 10G)

## Notes

- Only supports HTTP upstream (port 80)
- HTTPS upstream returns 501 Not Implemented
- This is a learning/demo prototype; production requires more polishing