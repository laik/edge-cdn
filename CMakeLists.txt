cmake_minimum_required(VERSION 3.10)
project(edge_proxy C)

# Set C standard
set(CMAKE_C_STANDARD 99)

# Find required packages
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)

# Find OpenSSL
if(APPLE)
    # On macOS, try to find Homebrew OpenSSL first
    find_path(OPENSSL_ROOT_DIR
        NAMES include/openssl/ssl.h
        PATHS /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3
        NO_DEFAULT_PATH)
endif()

find_package(OpenSSL REQUIRED)

# Add executable
add_executable(edge-proxy
    edge-proxy.c
)

# Link libraries
target_link_libraries(edge-proxy
    OpenSSL::Crypto
    Threads::Threads
)

# Include directories
target_include_directories(edge-proxy PRIVATE
    ${OPENSSL_INCLUDE_DIR}
)

# Compiler flags
if(MSVC)
    target_compile_options(edge-proxy PRIVATE /W4)
else()
    target_compile_options(edge-proxy PRIVATE -Wall -O2)
endif()

# Installation
install(TARGETS edge-proxy
    RUNTIME DESTINATION bin
)

# Print information about found OpenSSL
message(STATUS "OpenSSL version: ${OPENSSL_VERSION}")
message(STATUS "OpenSSL include dir: ${OPENSSL_INCLUDE_DIR}")
message(STATUS "OpenSSL libraries: ${OPENSSL_LIBRARIES}")