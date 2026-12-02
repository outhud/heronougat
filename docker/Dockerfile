# AOSP 7.1.2 build host for the Hero ART work: Ubuntu 16.04 + OpenJDK 8 + python2.
# Toolchains come from aosp/prebuilts; this image only supplies host tools.
FROM ubuntu:16.04
ENV DEBIAN_FRONTEND=noninteractive LANG=C.UTF-8 LC_ALL=C
RUN apt-get update && apt-get install -y --no-install-recommends \
      openjdk-8-jdk-headless python python3 git make bc m4 zip unzip rsync curl ca-certificates \
      libncurses5 libxml2-utils xsltproc gperf file procps \
    && rm -rf /var/lib/apt/lists/*
# Stage 5 (full platform build): 32-bit host prebuilts (prebuilts/misc bison, ...) need the i386 runtime.
RUN apt-get update && apt-get install -y --no-install-recommends \
      libc6-i386 lib32z1 lib32stdc++6 lib32ncurses5 \
    && rm -rf /var/lib/apt/lists/*
# Run as the invoking uid (docker run -u); give it a writable HOME.
ENV HOME=/tmp USER=builder
WORKDIR /aosp
# Jack 4.x (prebuilts/sdk, the 7.1 Java toolchain) talks to its local server over TLSv1/1.1,
# which OpenJDK 8u292 disables ("SSL error when connecting to the Jack server").
RUN sed -i 's/^jdk.tls.disabledAlgorithms=SSLv3, TLSv1, TLSv1.1, /jdk.tls.disabledAlgorithms=SSLv3, /' \
      /etc/java-8-openjdk/security/java.security
