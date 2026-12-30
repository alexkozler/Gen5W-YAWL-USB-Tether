FROM debian:bookworm-slim AS build
RUN dpkg --add-architecture armhf && apt-get update && \
    apt-get install -y --no-install-recommends autoconf automake ca-certificates \
      crossbuild-essential-armhf curl git libcurl4-openssl-dev:armhf \
      libssl-dev:armhf libtool make pkg-config python3 xz-utils && \
    rm -rf /var/lib/apt/lists/*

FROM build AS test
RUN apt-get update && apt-get install -y --no-install-recommends iproute2 iptables && \
    rm -rf /var/lib/apt/lists/*
