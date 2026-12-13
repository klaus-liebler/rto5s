# SPDX-License-Identifier: EUPL-1.2
#
# Linux environment for the CANopen interoperability test with lely-core (Lely Industries,
# Apache-2.0) as an independent master: GCC 16 (to build the IUT, tests/canopen_interop),
# lely-core's tools (coctl: a CiA 309-3 ASCII gateway, the master) and libraries, python-can for
# the bridge between the IUT and SocketCAN (vcan). See emulation/conformance/canopen/lely_interop.py.
#
#   docker build -t rto5s-canopen rto5s/tools/canopen
FROM gcc:16.2.0

RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build python3 python3-can iproute2 \
    git ca-certificates autoconf automake libtool pkg-config bc \
 && rm -rf /var/lib/apt/lists/*

# lely-core 3.2.0 does not build with GCC 16 as it is:
# - -w: it builds with -Werror, and GCC 16 warns about a string table in print.c (a char[64]
#   initialized with 64 characters, deliberately without NUL);
# - gnu17/gnu++17: its own standard (C23, GCC 16's default, removed ATOMIC_VAR_INIT);
# - the sed: coctl.c and cocat.c register a send callback without the bus_id parameter that
#   can_send_func_t gained, so the callback took the bus ID for its handle and coctl sent
#   nothing (GCC 14 and later refuse the incompatible pointer). The callbacks get the parameter.
ARG LELY_TAG=v3.2.0
RUN git clone --depth 1 --branch ${LELY_TAG} https://gitlab.com/lely_industries/lely-core.git /tmp/lely \
 && cd /tmp/lely \
 && sed -i 's/^int can_send(const struct can_msg \*msg, void \*data);/int can_send(const struct can_msg *msg, uint_least8_t bus_id, void *data);/; s/^can_send(const struct can_msg \*msg, void \*data)$/can_send(const struct can_msg *msg, uint_least8_t bus_id, void *data)/' \
    tools/coctl.c tools/cocat.c \
 && test "$(grep -c 'uint_least8_t bus_id, void \*data)' tools/coctl.c tools/cocat.c | cut -d: -f2 | paste -sd+ | bc)" = 4 \
 && autoreconf -i \
 && ./configure --disable-python --disable-tests --disable-unit-tests --disable-static CFLAGS="-O2 -w -std=gnu17" CXXFLAGS="-O2 -w -std=gnu++17" \
 && make -j"$(nproc)" && make install && ldconfig \
 && rm -rf /tmp/lely

WORKDIR /src
