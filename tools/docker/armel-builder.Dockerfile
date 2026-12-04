FROM debian:bookworm-slim

RUN dpkg --add-architecture armel \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
        file gcc-arm-linux-gnueabi libc6-dev-armel-cross libcrypt-dev:armel libmbedtls-dev:armel make \
    && rm -rf /var/lib/apt/lists/*
