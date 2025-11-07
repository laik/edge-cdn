# Use Alpine Linux as base image for a small footprint
FROM alpine:latest

# Install build dependencies
RUN apk add --no-cache \
    build-base \
    openssl-dev \
    cmake

# Set working directory
WORKDIR /app

# Copy source code
COPY . .

# Build the application using CMake
RUN mkdir build && \
    cd build && \
    cmake .. && \
    make

# Create a non-root user
RUN adduser -D edgeproxy

# Create cache directory and set permissions
RUN mkdir -p cache && \
    chown -R edgeproxy:edgeproxy /app

# Switch to non-root user
USER edgeproxy

# Expose port
EXPOSE 8080

# Set cache directory permissions
VOLUME ["/app/cache"]

# Run the application
CMD ["./build/edge-proxy", "0.0.0.0", "8080"]