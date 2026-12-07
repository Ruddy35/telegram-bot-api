# Image of the live harness of hot handovers and of the offline wire test of td-patch 0003. Run from the root of a
# telegram-bot-api checkout whose submodule td is checked out (git submodule update --init):
#
#   docker build -f handover/Dockerfile -t handover-harness .
#
# See handover/README.md for the experiments.
#
# TDLib in the image gets handover/0003-hot-handover-sessions.patch, handover/0004-elastic-main-sessions.patch and the
# test-only handover/0006-test-only-fake-session-count.patch after td-patches/0001 and 0002; the server never does.

FROM debian:bookworm-slim AS build
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates cmake g++ git gperf libssl-dev make zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# compilation of TDLib needs up to 3 GB of memory per job; decrease the number of jobs if the build runs out of memory
ARG BUILD_JOBS=2
RUN test -f td/CMakeLists.txt || { echo "td is empty: run git submodule update --init"; exit 1; } \
  && cp handover/0003-hot-handover-sessions.patch handover/0004-elastic-main-sessions.patch \
     handover/0006-test-only-fake-session-count.patch td-patches/ \
  && cmake -S handover -B build -DCMAKE_BUILD_TYPE=Release \
  && cmake --build build --target handover-harness wire-test -j "$BUILD_JOBS"

FROM debian:bookworm-slim
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates curl libssl3 zlib1g \
  && rm -rf /var/lib/apt/lists/* \
  && useradd --system --create-home --home-dir /data harness
COPY --from=build /src/build/handover-harness /src/build/wire-test /usr/local/bin/
COPY --from=build /src/td/td/generate/scheme/telegram_api.tl /src/td/td/generate/scheme/mtproto_api.tl /usr/local/share/handover/
ENV HARNESS_DIR=/data
USER harness
WORKDIR /data
VOLUME /data
ENTRYPOINT ["handover-harness"]
