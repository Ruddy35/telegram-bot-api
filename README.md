# Telegram Bot API

The Telegram Bot API provides an HTTP API for creating [Telegram Bots](https://core.telegram.org/bots).

If you've got any questions about bots or would like to report an issue with your bot, kindly contact us at [@BotSupport](https://t.me/BotSupport) in Telegram.

Please note that only global Bot API issues that affect all bots are suitable for this repository.

## Table of Contents
- [Installation](#installation)
- [Dependencies](#dependencies)
- [Usage](#usage)
- [Documentation](#documentation)
- [Moving a bot to a local server](#switching)
- [Moving a bot from one local server to another](#moving)
- [Changes of this fork](#fork)
- [License](#license)

<a name="installation"></a>
## Installation

The simplest way to build and install `Telegram Bot API server` is to use our [Telegram Bot API server build instructions generator](https://tdlib.github.io/telegram-bot-api/build.html).
If you do that, you'll only need to choose the target operating system to receive the complete build instructions.

In general, you need to install all `Telegram Bot API server` [dependencies](#dependencies) and compile the source code using CMake:

```sh
git clone --recursive https://github.com/tdlib/telegram-bot-api.git
cd telegram-bot-api
mkdir build
cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
cmake --build . --target install
```

<a name="dependencies"></a>
## Dependencies
To build and run `Telegram Bot API server` you will need:

* OpenSSL
* zlib
* C++17 compatible compiler (e.g., Clang 5.0+, GCC 7.0+, MSVC 19.1+ (Visual Studio 2017.7+), Intel C++ Compiler 19+) (build only)
* gperf (build only)
* CMake (3.10+, build only)

<a name="usage"></a>
## Usage

Use `telegram-bot-api --help` to receive the list of all available options of the Telegram Bot API server.

The only mandatory options are `--api-id` and `--api-hash`. You must obtain your own `api_id` and `api_hash`
as described in https://core.telegram.org/api/obtaining_api_id and specify them using the `--api-id` and `--api-hash` options
or the `TELEGRAM_API_ID` and `TELEGRAM_API_HASH` environment variables.

To enable Bot API features not available at `https://api.telegram.org`, specify the option `--local`. In the local mode the Bot API server allows to:
* Download files without a size limit.
* Upload files up to 2000 MB.
* Upload files using their local path and [the file URI scheme](https://en.wikipedia.org/wiki/File_URI_scheme).
* Use an HTTP URL for the webhook.
* Use any local IP address for the webhook.
* Use any port for the webhook.
* Set *max_webhook_connections* up to 100000.
* Receive the absolute local path as a value of the *file_path* field without the need to download the file after a *getFile* request.

The Telegram Bot API server accepts only HTTP requests, so a TLS termination proxy needs to be used to handle remote HTTPS requests.

By default the Telegram Bot API server is launched on the port 8081, which can be changed using the option `--http-port`.

<a name="documentation"></a>
## Documentation
See [Bots: An introduction for developers](https://core.telegram.org/bots) for a brief description of Telegram Bots and their features.

See the [Telegram Bot API documentation](https://core.telegram.org/bots/api) for a description of the Bot API interface and a complete list of available classes, methods and updates.

See the [Telegram Bot API server build instructions generator](https://tdlib.github.io/telegram-bot-api/build.html) for detailed instructions on how to build the Telegram Bot API server.

Subscribe to [@BotNews](https://t.me/botnews) to be the first to know about the latest updates and join the discussion in [@BotTalk](https://t.me/bottalk).

<a name="switching"></a>
## Moving a bot to a local server

To guarantee that your bot will receive all updates, you must deregister it with the `https://api.telegram.org` server by calling the method [logOut](https://core.telegram.org/bots/api#logout).
After the bot is logged out, you can replace the address to which the bot sends requests with the address of your local server and use it in the usual way.
If the server is launched in `--local` mode, make sure that the bot can correctly handle absolute file paths in response to `getFile` requests.

<a name="moving"></a>
## Moving a bot from one local server to another

If the bot is logged in on more than one server simultaneously, there is no guarantee that it will receive all updates.
To move a bot from one local server to another you can use the method [logOut](https://core.telegram.org/bots/api#logout) to log out on the old server before switching to the new one.

If you want to avoid losing updates between logging out on the old server and launching on the new server, you can remove the bot's webhook using the method
[deleteWebhook](https://core.telegram.org/bots/api#deletewebhook), then use the method [close](https://core.telegram.org/bots/api#close) to close the bot instance.
After the instance is closed, locate the bot's subdirectory in the working directory of the old server by the bot's user ID, move the subdirectory to the working directory of the new server
and continue sending requests to the new server as usual.
After a [hot handover](RESTARTS.md#hot-handover) of this fork the database of the bot can be in the subdirectory `1` of the bot's subdirectory, and the file `db` there names its slot, so move the whole subdirectory, including `db` and `1`.
If the new server doesn't support database slots, for example the original server, first apply the downgrade step of [Database slots](RESTARTS.md#database-slots).

<a name="fork"></a>
## Changes of this fork

* **Graceful restarts of TDLib instances.** Memory of the TDLib instance of a bot grows with every user, chat and file
  the bot has seen. The server can close and reopen the instance of a bot on the fly, which releases its memory, without
  failing requests, losing or duplicating updates or affecting other bots. See [RESTARTS.md](RESTARTS.md).
* **Hot handovers.** With `--tdlib-restart-hot-handover` a restart hands the bot over to a new TDLib instance, while
  the old one answers requests until the new one is connected and finishes its active requests, so requests and
  updates pause for less than a second; every restart is a hot handover then, also of a bot, for which Telegram
  allows only 1 main session: such a bot uses 2 main sessions during a handover, one more than allowed. If Telegram
  enforces the limit, it invalidates the key of the bot, and the server deletes the database and files of the bot; the
  owner of the fork accepted this risk after live tests, in which it wasn't enforced
  ([RESTARTS.md](RESTARTS.md#when-it-applies)). The option applies to all bots of the server. The new instance
  continues the main sessions of the old one, so that it receives the updates, which Telegram kept for them, and the
  server skips the queries, which an instance already queued ([RESTARTS.md](RESTARTS.md#session-continuation)). See
  [RESTARTS.md](RESTARTS.md#hot-handover).
* **Metrics.** `GET http://<stat address>:<stat port>/metrics` returns metrics of every bot and of the server in the
  Prometheus text format: requests, updates, webhook deliveries, files, CPU time, memory, disk usage, objects in memory
  of TDLib instances and restarts. See [METRICS.md](METRICS.md).
* **Missing messages.** The server always checks, that it receives every message of private chats and basic groups of
  each bot from TDLib, by the sequence of their identifiers, and counts and logs the missing ones by the phase of a
  restart or a hot handover, in which they were lost, and the messages, which it receives again or later, with what
  became of them; it queues such a message at most once, whichever instance and path of TDLib gave it again. See
  [METRICS.md](METRICS.md#missing-messages).
* **Numbered TDLib instances in the log.** The log tag of the lines of a bot is `<bot id>.<n>`, where `<n>` numbers its
  TDLib instances, so the lines of the old and the new instance of a restart differ. See
  [RESTARTS.md](RESTARTS.md#log-messages).
* **CPU and memory accounting by bots.** CPU time of each bot is estimated by sampling with `SIGPROF`; memory of each
  bot is estimated by sampling of memory allocations with a reported standard deviation. See [METRICS.md](METRICS.md).
* **Access token of the statistics port.** The statistics page and `/metrics` are accessible only with the token
  `--http-stat-token`; without it all requests are denied. After an update from a version without the token, set it
  on the server and pass it to Prometheus and to scripts, which use the port. See [Security](#security).
* **Verification.** [VERIFICATION.md](VERIFICATION.md) lists the claims about the changes, how they are proven and
  tested, and how to repeat the checks; `test/run_all.sh <build dir>` runs all tests.
* **Architecture.** [docs/architecture](docs/architecture/README.md) describes the source code of the server for
  developers: threads, the path of a request and of an update, webhooks, persistence, the changes of this fork, recipes
  for common modifications and merging with the upstream repository.

| Option | Default | Meaning |
|---|---|---|
| `--tdlib-restart-memory-limit-mib=<MiB>` | disabled | Restart the instance using the most memory while resident memory of the server exceeds the limit |
| `--tdlib-restart-bot-memory-limit-mib=<MiB>` | disabled | Restart the instance of a bot, which uses more memory than the limit |
| `--tdlib-restart-min-uptime-seconds=<seconds>` | 3600 | Minimum uptime of an instance before a restart because of a memory limit |
| `--tdlib-restart-interval-seconds=<seconds>` | disabled | Restart each instance after the uptime |
| `--tdlib-restart-drain-timeout-seconds=<seconds>` | 30 | Maximum time to wait for active requests of a bot before a restart is cancelled |
| `--tdlib-restart-cooldown-seconds=<seconds>` | 10 | Minimum delay between starts of restarts |
| `--malloc-trim` | disabled | Return free memory to the OS after restarts; only for glibc |
| `--tdlib-restart-hot-handover` | disabled | Hand a bot over to a new TDLib instance during every restart: requests and updates pause for less than a second; a bot with 1 main session uses 2 during a handover, so Telegram may invalidate its key, and then its data is deleted; see [RESTARTS.md](RESTARTS.md#hot-handover) |
| `--tdlib-restart-no-session-continuation` | disabled | With `--tdlib-restart-hot-handover`, don't let the new instance continue the main sessions of the old one; see [RESTARTS.md](RESTARTS.md#session-continuation) |
| `--message-unload-delay-seconds=<seconds>` | TDLib default | Delay after which unused messages are unloaded from memory of TDLib instances |
| `--cpu-sampling-rate-hz=<Hz>` | 100 | Samples per second of CPU time of a thread; 0 disables CPU accounting |
| `--memory-sampling-interval-kib=<KiB>` | 64 | Mean size of allocated memory between samples; 0 disables memory accounting |
| `--http-stat-token=<token>` | `TELEGRAM_HTTP_STAT_TOKEN` or empty | Access token of the statistics port, at least 16 printable ASCII characters without spaces; whitespace around it is ignored; all requests are denied if it is empty |

The name of every option with a quantity ends with its unit: `-seconds`, `-mib` (1 MiB = 1048576 bytes), `-kib`
(1 KiB = 1024 bytes) or `-hz` (samples per second). The same holds for environment variables of the Docker image and
for lines added to the statistics page; metrics have their units in their names too, for example, `_bytes` or
`_seconds`. Options of the original server keep their names.

`GET http://<stat address>:<stat port>/?restart=<bot_id>|all` requests a restart manually.

Memory accounting replaces memory allocation functions and works only on Linux with dynamically linked glibc; build with
`-DTELEGRAM_BOT_API_HEAP_SAMPLING=OFF` to keep the original functions. CPU accounting works only on Linux. Numbers of
objects in memory of TDLib instances, graceful restarts and webhooks of long-running bots, and hot handovers require
small patches of TDLib from [td-patches](td-patches/README.md), which are applied by CMake automatically, so `git` is
needed for the build.

<a name="security"></a>
### Security

Check every port and path that is opened to the internet: the server, its log and its data contain tokens of bots and
other secrets, and an opened port or directory leaks them. Open only the API port and only through a TLS proxy.

* **The statistics port** (`--http-stat-port`) must never be opened to the internet. The page `/` shows tokens of bots
  and URLs of their webhooks, `/metrics` shows identifiers and usernames of bots and their load, `/?v=<level>` changes
  the verbosity level of the log and `/?restart=` restarts TDLib instances. Every request must have the header
  `Authorization: Bearer <token>` with the token `--http-stat-token` (environment variable `TELEGRAM_HTTP_STAT_TOKEN`).
  The token is empty by default, so all requests are denied with 403 until it is set, and the server writes a warning
  about it to the log at any verbosity level; generate it, for example, with `openssl rand -hex 32`. Wrong or missing
  tokens are rejected with 401. The token is sent in plain text, so it doesn't replace network isolation: publish the
  port only to the internal network, for example, to `127.0.0.1` or to the network of Prometheus. See also
  [Known limitations](#known-limitations).
* **The API port** (`--http-port`) accepts plain HTTP, so tokens of bots and contents of requests must reach it only
  through a TLS termination proxy or the internal network. The server works with any valid bot token sent to it, and
  in the local mode (`--local`) a request with any bot token, for example, of a just created bot, can send to Telegram
  any file the server can read (`file://` URIs), receives absolute paths of files and can set a webhook to any local IP
  address, so the server sends requests to the internal network. Don't open the API port of a server in the local mode
  to the internet.
* **The log** contains tokens: log lines of a bot have its token in the name of its actor; at the verbosity level 3
  and higher requests and answers are logged with their contents, and on a crash the server writes the last 1 MiB of
  messages of the level `--memory-verbosity` (3 by default) to the log. The access token of the statistics port gets
  there too: requests with a method other than `GET` and `POST` are logged with all their headers at the level 3, and
  headers of all requests are logged at the level 4. Store and ship the log as a secret.
* **The working directory** (`--dir`) contains directories named by tokens of bots, databases of TDLib instances with
  messages and files, and `webhooks_db.binlog` with webhook URLs and secret tokens. Never serve it or `--temp-dir` by
  an HTTP server, and keep them readable only by the server.

<a name="known-limitations"></a>
### Known limitations

Limitations of the access token of the statistics port, which may be removed later:

* **Failed attempts aren't logged or limited.** A request with a wrong or missing token gets 401 without a message in
  the log, the connection stays open, and the number of attempts isn't limited. Use a random token, for example, from
  `openssl rand -hex 32`, rather than a password, which can be guessed.
* **One token gives full access.** The same token opens `/metrics`, the page `/` with tokens of all bots, `/?restart=`
  and `/?v=`, so the token in the configuration of Prometheus must be protected as tokens of the bots.
* **Only `Authorization: Bearer` is accepted.** A browser can't add the header to a typed URL and doesn't ask for the
  token, so open the pages with `curl` or another HTTP client.
* **The token isn't removed from the log.** Headers of requests, including the token, are logged at the verbosity
  level 3 for methods other than `GET` and `POST` and at the level 4 for all requests, also to the memory log, which is
  written to the log on a crash; see "The log" in [Security](#security).
* **The option `--http-stat-token` is visible to all local users** in the command line of the process, for example, in
  `ps`. Pass the token in the environment variable `TELEGRAM_HTTP_STAT_TOKEN` instead, for example, with
  `EnvironmentFile=` of systemd or `docker run --env-file`.
* **Bodies of requests are received before the token is checked.** The server writes the whole body of a request to
  the statistics port to temporary files in `--temp-dir` and checks the token only then, so a client without the token
  can use disk space and CPU time of the server until it gets 401.

### Docker

The image is configured by environment variables: `TELEGRAM_<NAME>=<value>` becomes the option `--<name>=<value>`,
where `<name>` is in lower case with `-` instead of `_`; the value `true` passes an option without a value, such as
`--local`, and `false` or an empty value omits the option. `TELEGRAM_API_ID` and `TELEGRAM_API_HASH` are required; the
server reads them and `TELEGRAM_HTTP_STAT_TOKEN` itself, so the secrets don't appear in the command line. Arguments after the image name are passed
after these options and override them.

```
git clone --recursive https://github.com/Ruddy35/telegram-bot-api.git
cd telegram-bot-api
docker build -t telegram-bot-api .
docker run -d --name telegram-bot-api --stop-timeout 60 \
  -e TELEGRAM_API_ID=<api_id> -e TELEGRAM_API_HASH=<api_hash> -e TELEGRAM_LOCAL=true \
  -e TELEGRAM_TDLIB_RESTART_MEMORY_LIMIT_MIB=5500 -e TELEGRAM_TDLIB_RESTART_BOT_MEMORY_LIMIT_MIB=1500 \
  -e TELEGRAM_HTTP_STAT_TOKEN=<token> \
  -p 8081:8081 -p 127.0.0.1:8082:8082 -v telegram-bot-api:/var/lib/telegram-bot-api telegram-bot-api
```

The same with Docker Compose:

```yaml
services:
  telegram-bot-api:
    build: .
    restart: unless-stopped
    stop_grace_period: 60s
    environment:
      TELEGRAM_API_ID: <api_id>
      TELEGRAM_API_HASH: <api_hash>
      TELEGRAM_LOCAL: "true"
      TELEGRAM_TDLIB_RESTART_MEMORY_LIMIT_MIB: 5500
      TELEGRAM_TDLIB_RESTART_BOT_MEMORY_LIMIT_MIB: 1500
      TELEGRAM_HTTP_STAT_TOKEN: <token>
    ports:
      - "8081:8081"
      - "127.0.0.1:8082:8082"
    volumes:
      - telegram-bot-api:/var/lib/telegram-bot-api
volumes:
  telegram-bot-api:
```

* Images are published only by releases. A release is made by "Run workflow" of the workflow
  `.github/workflows/docker.yml` ("Release") on the branch `master`: it builds the image, publishes it to the GitHub
  Container Registry as `ghcr.io/ruddy35/telegram-bot-api:<tag>`, then creates the tag and the GitHub Release, whose
  notes name the upstream commit the release contains. The tag is `v<Bot API version>.<N>`, where the Bot API version
  is `project(VERSION)` of `CMakeLists.txt` and `<N>` counts the releases of the fork on that version from 1: `v10.3.2`
  is the second release of the fork on Bot API 10.3, and the first release after a merge of upstream Bot API 10.4 is
  `v10.4.1`. A final release also becomes `latest`, so `latest` is the newest final release; a pre-release (the input
  `prerelease` of the workflow), such as `v10.3.2-rc1`, doesn't move it, and its final release gets the same number,
  `v10.3.2`. Nothing is built on push, and the tags `master` and `sha-<commit>` are no longer published: their
  images, and `latest` until the first release, are old builds of `master`; they can be deleted in the settings of the
  package. Run the workflow on another branch to only build its image, as a check. Use
  `image: ghcr.io/ruddy35/telegram-bot-api:<version tag>` instead of `build: .` to run the published image; for an
  image that never changes, pin its digest (`@sha256:...`), because `latest` moves with every release, and a release
  that failed after publishing its image replaces that image when you re-run it, or run the workflow on `master` again
  if `master` has moved (a run refuses a commit that is no longer the head of `master`). GitHub refuses to create the
  release of a commit that changes `.github/workflows` once the commit is no longer a branch head, so don't merge into
  `master` while such a release runs (the first release is one); if it fails that way, run the workflow on `master`
  again.
* The image sets `TELEGRAM_DIR=/var/lib/telegram-bot-api`, `TELEGRAM_TEMP_DIR=/tmp/telegram-bot-api`,
  `TELEGRAM_HTTP_PORT=8081` and `TELEGRAM_HTTP_STAT_PORT=8082`. Data of bots is kept in the volume.
* The port 8082 serves statistics and `/metrics` and allows to restart TDLib instances and to change the verbosity
  level, so publish it only to the internal network, for example, as `127.0.0.1:8082:8082`, and set
  `TELEGRAM_HTTP_STAT_TOKEN`; without it all requests to the port are denied. For example,
  `curl -H "Authorization: Bearer <token>" http://127.0.0.1:8082/metrics`. See [Security](#security).
* Environment variables of a container, including the API hash and the token, are shown by `docker inspect` to
  everyone who has access to the Docker daemon.
* The server runs as the user `telegram-bot-api`, so a mounted host directory must be writable by it.
* The server needs time to close TDLib instances on stop, hence `--stop-timeout 60` and `stop_grace_period: 60s`.
* The log is written to the standard error stream, which `docker logs` shows. By default it contains only fatal errors,
  the warning that the statistics port is denied without the token and, on a crash, the last messages of the memory log
  (see [Security](#security)); `TELEGRAM_VERBOSITY=1` adds errors and `TELEGRAM_VERBOSITY=2` adds warnings, including
  messages about restarts of TDLib instances.
* Building of the image takes about 20 minutes on 4 cores and needs up to 3 GB of memory per compilation job;
  `--build-arg BUILD_JOBS=2` decreases the number of jobs from 4.

<a name="license"></a>
## License
`Telegram Bot API server` source code is licensed under the terms of the Boost Software License. See [LICENSE_1_0.txt](http://www.boost.org/LICENSE_1_0.txt) for more information.
