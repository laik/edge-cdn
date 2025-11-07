#!/bin/bash

# Test script for edge-proxy

echo "Starting edge-proxy on port 8080..."
echo "Press Ctrl+C to stop"

# Start the edge proxy in the background
./edge-proxy 0.0.0.0 8080 --max-items 1000 --max-bytes 100M &

# Give it a moment to start
sleep 2

# Show that it's running
echo "Edge proxy is running. Test with:"
echo "curl -v \"http://127.0.0.1:8080/http://example.com/\""

# Wait for user to press Enter to stop
echo "Press Enter to stop the server..."
read

# Kill the background process
pkill -f "./edge-proxy"
echo "Edge proxy stopped."