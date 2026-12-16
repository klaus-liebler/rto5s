# SPDX-License-Identifier: MIT
#
# Linux build environment for the sanitizer and fuzzing presets (linux-asan, linux-afl; see
# docs/fuzzing.md): GCC 16 (the project's one compiler) with AddressSanitizer, which MinGW lacks,
# and AFL++ built against GCC 16's plugin API (afl-g++-fast: edge coverage, persistent mode); dosfstools
# and mtools for the FAT compatibility test (tools/fat_compat.py); scapy, ipv6toolkit, THC-IPv6,
# iproute2 and tcpdump for the IPv6 conformance and robustness runs against apps/net_tap on a TAP
# device (docs/ipv6.md: docker run --cap-add NET_ADMIN --device /dev/net/tun).
#
#   docker build -t rto5s-fuzz rto5s/tools/fuzz
FROM gcc:16.2.0

RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build python3 openssl git ca-certificates \
    dosfstools mtools \
    python3-scapy ipv6toolkit thc-ipv6 iproute2 tcpdump \
 && rm -rf /var/lib/apt/lists/*

# AFL++: afl-fuzz, its tools and the GCC plugin (no LLVM in this image). SIMPLE_FILES: findings
# named id_000000... instead of id:000000,... - the campaign writes into the Windows checkout, and
# NTFS has no ':' in file names.
ARG AFL_TAG=v4.40c
RUN git clone --depth 1 --branch ${AFL_TAG} https://github.com/AFLplusplus/AFLplusplus.git /tmp/afl \
 && sed -i 's|^// #define SIMPLE_FILES|#define SIMPLE_FILES|' /tmp/afl/include/config.h \
 && grep -q '^#define SIMPLE_FILES' /tmp/afl/include/config.h \
 && make -C /tmp/afl -j"$(nproc)" all NO_PYTHON=1 \
 && make -C /tmp/afl -f GNUmakefile.gcc_plugin -j"$(nproc)" \
 && make -C /tmp/afl install \
 && test -x /usr/local/bin/afl-g++-fast \
 && rm -rf /tmp/afl

WORKDIR /src
