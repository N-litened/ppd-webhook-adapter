# ppd-webhook-adapter

Forwards what changes on a [Pippodrome](https://pippodrome.com) trading server
— trades, clients, trading accounts — to your application as **webhooks**.

A Pippodrome server tells its integrations about changes over a WebSocket: a
connection your service has to keep open, log in on, re-read after every
disconnect, and never miss a message of. If you would rather write a plain
HTTP handler that is called once per change, run this adapter beside it. The
adapter is the stateful part; your application stays stateless.

```
 Pippodrome server                ppd-webhook-adapter               your application
┌─────────────────┐  WebSocket   ┌──────────────────────┐  HTTP POST  ┌──────────────┐
│  /api/manager   │◄────────────►│ logs in as a manager │────────────►│  /webhook    │
│                 │  JSON-RPC    │ follows what changes │  one event  │  answers 2xx │
└─────────────────┘              │ remembers its place  │  at a time  └──────────────┘
                                 └──────────────────────┘
```

- **Three event types today** — trade records, clients and trading accounts —
  each as `updated`, `deleted` and `reset` events carrying the record exactly
  as the server's API answers it. [docs/events.md](docs/events.md)
- **Delivered at least once, in order.** An event is repeated until your
  endpoint answers 2xx; the next event of its type is not sent before that.
  The three types are delivered side by side.
  [docs/delivery.md](docs/delivery.md)
- **Signed** as [Standard Webhooks](https://www.standardwebhooks.com) are, so
  the libraries that verify those verify these.
- **Nothing lost across restarts or outages** — the adapter's, the server's
  or your endpoint's. It keeps its place on disk and goes on from there.
- **One program, no runtime to install.** Runs on a command line, as a systemd
  service on Linux, or as a Windows service; 64-bit.

It talks to the server only through the public manager API (`/api/manager`),
whose protocol every Pippodrome server documents at
`https://<server>/api/manager/protocol.md`.

## Try it in five minutes

You need the built program (see [Building](#building)), Python 3.8 or later
for the example handler, and a manager login on a Pippodrome server — or no
server at all: see [Without a trading server](#without-a-trading-server).

**1. Make a signing secret.**

```sh
ppd-webhook-adapter --generate-secret
# whsec_9mJLqjkgDMShuGf5+Eis1ARZK+GuT/G+hGPsgxktkcM=
```

**2. Start the example handler** in one terminal. It checks each signature and
prints each event.

```sh
python3 examples/webhook_handler.py --secret whsec_9mJL...
# Listening on http://127.0.0.1:8000/ — signatures checked
```

**3. Write the configuration.** Copy `ppd-webhook-adapter.example.toml` to
`ppd-webhook-adapter.toml` and fill in the server, the login and the secret:

```toml
[server]
url = "wss://trade.example.com/api/manager"
login = 1000
password = "the manager's password"

[webhook]
url = "http://127.0.0.1:8000/webhook"
secret = "whsec_9mJL..."

[events.trades]
[events.clients]
[events.accounts]
```

**4. Check it**, then run it.

```sh
ppd-webhook-adapter --check
# INFO  server: logged in as manager 1000, accounts pattern "*"
# INFO  http://127.0.0.1:8000/webhook answered HTTP 204 to a test event
# INFO  check passed

ppd-webhook-adapter
```

Now change something on the server — make a deposit, open a trade, edit a
client — and watch the handler:

```
2026-12-12T16:04:15.857Z  client.updated    client 203: Alice Martin <alice@example.com>, kyc-none
2026-12-12T16:04:16.448Z  account.updated   account 203: group demo, leverage 1:100, enabled, client 203
2026-12-12T16:04:17.957Z  trade.updated     account 203: op-balance of 10000 (ticket 10006, "deposit")
2026-12-12T16:04:18.051Z  trade.updated     account 203: ticket 10007 op-buy 0.1 EURUSD at 1.1002, ts-open-normal, profit -2
2026-12-12T16:04:19.565Z  trade.updated     account 203: ticket 10007 op-buy 0.1 EURUSD at 1.1002, ts-closed-normal, profit 48
```

Stop the handler, change something else, start it again: the event arrives
late, not never. `--fail-rate 0.3` makes the handler refuse three events in
ten, to watch them come again.

### Without a trading server

`tests/mock_server.py` is a small stand-in for a server's manager endpoint
that changes a trade, an account or a client every few seconds:

```sh
pip install websockets
python3 tests/mock_server.py --port 8080
```

Point the adapter at it with `url = "ws://127.0.0.1:8080/api/manager"`,
`login = 100` and `password = "secret"`.

## Building

The program is one file, `ppd-webhook-adapter.cpp`, and three header-only
libraries that come with it in `third_party/`. There is nothing to download
and no package manager to run.

### Linux

Needs a C++20 compiler (GCC 11 or later, or Clang 14 or later), CMake and the
OpenSSL headers:

```sh
sudo apt install g++ cmake libssl-dev        # Debian, Ubuntu
sudo dnf install gcc-c++ cmake openssl-devel # Fedora, RHEL

cmake -B build
cmake --build build
```

`build/` then holds `ppd-webhook-adapter` and, beside it, what installs it as
a service. Without CMake, one line does the same:

```sh
g++ -std=c++20 -O2 -o ppd-webhook-adapter ppd-webhook-adapter.cpp -lssl -lcrypto -pthread
```

### Windows

Needs Visual Studio 2022 or later with the *Desktop development with C++*
workload — or the Build Tools alone — and nothing else. Open
`ppd-webhook-adapter.sln` and build, or from a *Developer Command Prompt*:

```bat
msbuild ppd-webhook-adapter.sln -p:Configuration=Release
```

`bin\Release\` then holds `ppd-webhook-adapter.exe`, `install.cmd`,
`start.cmd`, `stop.cmd`, `uninstall.cmd` and the example configuration. The
folder is self-contained: copy it to the machine that will run it, which needs
neither Visual Studio nor any runtime.

## Running

**On a command line**, anywhere: `ppd-webhook-adapter --config <file>`, and
Ctrl+C to stop. It logs to the console and keeps its state in a `state` folder
beside the configuration file.

**As a systemd service** on Linux, from the build folder:

```sh
sudo build/install.sh                         # installs and enables; does not start
sudoedit /etc/ppd-webhook-adapter/config.toml
sudo systemctl start ppd-webhook-adapter
sudo systemctl stop ppd-webhook-adapter
systemctl status ppd-webhook-adapter
journalctl -u ppd-webhook-adapter -f          # its log
sudo build/uninstall.sh                       # keeps configuration and state; --purge removes them
```

The service runs as its own unprivileged user, starts with the system and is
started again if it ever ends. Its state is in `/var/lib/ppd-webhook-adapter`.

**As a Windows service**, from an elevated command prompt in the output folder:

```bat
install.cmd        & rem registers the service; makes ppd-webhook-adapter.toml from the example
notepad ppd-webhook-adapter.toml
start.cmd
stop.cmd
uninstall.cmd      & rem removes the service; the folder stays as it is
```

The service runs the program in that folder with the configuration in that
folder, as the low-privileged `LocalService` account, starts with Windows and
is started again if it ever ends. Its state is in the folder's `state`
subfolder and its log in `ppd-webhook-adapter.log`.

To run **several adapters on one machine** — one per trading server — give
each a name: `install.sh --name ppd-webhook-adapter-live` on Linux, and on
Windows a copy of the folder installed with `install.cmd ppd-webhook-adapter-live`
(the other scripts take the same name).

## Documentation

| | |
| --- | --- |
| [docs/configuration.md](docs/configuration.md) | Every setting, the manager login the adapter needs, the command line and its exit statuses. |
| [docs/events.md](docs/events.md) | The event types and their payloads, field by field, with examples. |
| [docs/delivery.md](docs/delivery.md) | What your endpoint can rely on: repeats, order, signatures, and what the adapter remembers. |
| [examples/webhook_handler.py](examples/webhook_handler.py) | A complete handler in Python, standard library only. |

## Writing your handler

The whole contract, in the order a handler meets it:

1. **Check the signature** over the raw body, and refuse a request whose
   timestamp is more than five minutes off.
2. **Answer 2xx to an event you have already handled** — one whose
   `webhook-id` you have seen — without doing its work again.
3. **Act on `type`**: store the record of an `updated`, remove that of a
   `deleted`, drop all of a kind on `reset`. **Answer 2xx to a type you do not
   know**, so that later versions can add types without stalling you.
4. **Answer 2xx quickly**, within `timeout-seconds`. Any other answer, or
   none, brings the same event again — and holds back the later events of its
   type until it is taken.

## Tests

```sh
pip install websockets
python3 tests/test_adapter.py --adapter build/ppd-webhook-adapter
```

runs the built program against a mock server and an endpoint that records
what it is sent: forwarding, repeats and their order, restarts and crashes in
the middle of a delivery, reconnects, a restored server, TLS.
`tests/test_service.py` installs it as a real service with the scripts above
and removes it again; it is meant for a throwaway machine. Both run on Linux
and Windows on every push ([.github/workflows/ci.yml](.github/workflows/ci.yml)),
which also keeps the built programs as artifacts of each run.

## How it is made

`ppd-webhook-adapter.cpp` reads top to bottom: configuration, transport, the
server connection, the event sources, the streams that deliver. It uses:

| Library | For | Licence |
| --- | --- | --- |
| [nlohmann/json](https://github.com/nlohmann/json) 3.12.0 | JSON | MIT |
| [toml++](https://github.com/marzer/tomlplusplus) 3.5.1 | the configuration file | MIT |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.70.0 | WebSocket and HTTP on Linux, over OpenSSL | MIT |

On Windows the WebSocket, HTTP and TLS are Windows' own (WinHTTP), so a build
needs nothing installed, certificates are those of the Windows certificate
store, and TLS is patched by Windows Update. On Linux TLS is the system's
OpenSSL, the one library the program links that is not in this repository.

**Adding an event type** is adding one entry to `event_types()` in the source:
a `Records::Kind` naming the topic that announces the collection, the field
that identifies a record, and how the collection is read — the `-changed`
method the manager API has for it, the method that answers it whole
(payments, groups, instruments), or both. The delivery, the state and the
configuration table come with it.

## Licence

[MIT](LICENSE). The libraries in `third_party/` are under their own MIT
licences, in `third_party/licenses/`.
