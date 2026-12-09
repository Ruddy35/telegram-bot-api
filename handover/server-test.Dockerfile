# TEST ONLY: image of the Bot API server for the server-level acceptance test of hot handovers
# (handover/server_test.py, see the section "Server-level acceptance test" in handover/README.md). Never deploy it.
#
# It is the production build of the repository's Dockerfile plus the test-only TDLib patch
# handover/0006-test-only-fake-session-count.patch, which is copied to td-patches/ inside the image: with the environment
# variable TDLIB_TEST_SESSION_COUNT=n TDLib acts as if the Telegram server allowed the bot n main sessions, so that a
# test bot without tmp_sessions exercises hot handovers. Without the variable the server behaves as the production one.
# The repository's td-patches/ are not changed. Run from the root of a checkout of the branch under test, which has the
# hot handover of the server (td-patches/0003 and 0004 and --tdlib-restart-hot-handover), with the submodule td checked
# out (git submodule update --init):
#
#   docker build -f handover/server-test.Dockerfile -t telegram-bot-api:hh-test .
#
# or handover/run_tests.sh server-build. Everything else, including the entrypoint and its environment variables, is
# the same as in the repository's Dockerfile; keep both in sync.

FROM debian:bookworm-slim AS build
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates cmake g++ git gperf libssl-dev make zlib1g-dev \
  && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# compilation of TDLib needs up to 3 GB of memory per job; decrease the number of jobs if the build runs out of memory
ARG BUILD_JOBS=2
RUN test -f td/CMakeLists.txt || { echo "td is empty: run git submodule update --init"; exit 1; } \
  && { test -f td-patches/0003-hot-handover-sessions.patch && test -f td-patches/0004-successor-temp-key.patch \
       || { echo "td-patches/0003 and 0004 are missing: build the branch with the server's hot handover"; exit 1; }; } \
  && cp handover/0006-test-only-fake-session-count.patch td-patches/ \
  && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  && cmake --build build --target telegram-bot-api -j "$BUILD_JOBS"

FROM debian:bookworm-slim
# glibc of the image is linked dynamically, which memory accounting of bots needs
RUN apt-get update \
  && apt-get install -y --no-install-recommends ca-certificates libssl3 zlib1g \
  && rm -rf /var/lib/apt/lists/* \
  && useradd --system --create-home --home-dir /var/lib/telegram-bot-api telegram-bot-api \
  && install -d -o telegram-bot-api /tmp/telegram-bot-api
COPY --from=build /src/build/telegram-bot-api /usr/local/bin/telegram-bot-api
COPY docker/entrypoint.sh /usr/local/bin/docker-entrypoint.sh
ENV TELEGRAM_DIR=/var/lib/telegram-bot-api \
    TELEGRAM_TEMP_DIR=/tmp/telegram-bot-api \
    TELEGRAM_HTTP_PORT=8081 \
    TELEGRAM_HTTP_STAT_PORT=8082
LABEL org.opencontainers.image.description="TEST ONLY: telegram-bot-api with handover/0006-test-only-fake-session-count.patch"
# the commit of the checkout (handover/run_tests.sh server-build passes it); server_test.py prints it in each summary
ARG SOURCE_COMMIT=unknown
LABEL source_commit=$SOURCE_COMMIT
USER telegram-bot-api
VOLUME /var/lib/telegram-bot-api
# 8082 is the statistics port with /metrics; it must be accessible only from the internal network
EXPOSE 8081 8082
ENTRYPOINT ["docker-entrypoint.sh"]
