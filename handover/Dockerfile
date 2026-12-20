# Image of the live harness of hot handovers and of the offline tests of the TDLib patches of hot handovers (the wire
# test of td-patch 0003, the successor-key test of td-patch 0004 and the continuation test of td-patch 0008, which
# continues the main sessions across a handover). Run from the root of a telegram-bot-api checkout whose submodule td
# is checked out (git submodule update --init):
#
#   docker build -f handover/Dockerfile -t handover-harness:latest .
#
# See handover/README.md for the experiments.
#
# TDLib in the image gets the td-patches of the repository (0001-0005, 0008 and 0009, the hot handover patches 0003,
# 0004, 0005 and 0008 among them), as the server does, and the test-only patches
# handover/0006-test-only-fake-session-count.patch, handover/0007-test-only-trust-test-rsa-key.patch and
# handover/0090-test-only-hold-hooks.patch, applied in the order of the names; the server never gets them.

FROM debian:bookworm-slim AS build
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates cmake g++ git gperf libssl-dev make zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# compilation of TDLib needs up to 3 GB of memory per job; decrease the number of jobs if the build runs out of memory
ARG BUILD_JOBS=2
RUN test -f td/CMakeLists.txt || { echo "td is empty: run git submodule update --init"; exit 1; } \
  && cp handover/0006-test-only-fake-session-count.patch handover/0007-test-only-trust-test-rsa-key.patch \
    handover/0090-test-only-hold-hooks.patch td-patches/ \
  && cmake -S handover -B build -DCMAKE_BUILD_TYPE=Release \
  && cmake --build build --target handover-harness wire-test successor-key-test continuation-test -j "$BUILD_JOBS"

FROM debian:bookworm-slim
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates curl libssl3 zlib1g \
  && rm -rf /var/lib/apt/lists/* \
  && useradd --system --create-home --home-dir /data harness
COPY --from=build /src/build/handover-harness /src/build/wire-test /src/build/successor-key-test \
  /src/build/continuation-test /usr/local/bin/
COPY --from=build /src/td/td/generate/scheme/telegram_api.tl /src/td/td/generate/scheme/mtproto_api.tl /usr/local/share/handover/
ENV HARNESS_DIR=/data
USER harness
WORKDIR /data
VOLUME /data
ENTRYPOINT ["handover-harness"]
