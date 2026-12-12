# Configuration

The adapter reads one [TOML](https://toml.io) file:

- the file `--config <file>` names; or else
- `ppd-webhook-adapter.toml` in the current folder; or else
- `ppd-webhook-adapter.toml` beside the program.

[`ppd-webhook-adapter.example.toml`](../ppd-webhook-adapter.example.toml) is a
commented file to start from. A setting the adapter does not know, or a value
it cannot use, stops it at start with exit status 78 and a line that names the
setting — a misspelt setting never silently falls back to a default.
`ppd-webhook-adapter --check` goes further: it logs in to the server and posts
one test event to each endpoint.

A relative path in the file is relative to the file's own folder.

A smallest complete file:

```toml
[server]
url = "wss://trade.example.com/api/manager"
login = 1000
password = "…"

[webhook]
url = "https://crm.example.com/hooks/trading"
secret = "whsec_…"

[events.trades]
[events.clients]
[events.accounts]
```

## `[server]` — the trading server

| Setting | Default | Meaning |
| --- | --- | --- |
| `url` | required | The server's manager endpoint, in full: `wss://trade.example.com/api/manager`, or `ws://host:port/api/manager` without TLS. `https://` and `http://` are read as `wss://` and `ws://`, and an address with no path at all is taken to mean `/api/manager`. |
| `login` | required | The manager's account number. |
| `password` | required | The manager's password. The environment variable `PPD_WEBHOOK_ADAPTER_SERVER_PASSWORD`, when set, is used instead, so the file need not hold it. |
| `tls-verify` | `true` | Whether the server's certificate must be valid for its name. `false` accepts any certificate — for a test server only: nothing then proves who the adapter gives the password to. |
| `ca-file` | the system's | A PEM file of the certificate authorities to trust instead of the system's, for a server with a private one. Linux only: on Windows, import the authority into the Windows certificate store. |
| `ping-interval-seconds` | `20` | How often the adapter pings the server. A ping keeps the connection open through proxies and finds a dead one. |
| `request-timeout-seconds` | `120` | How long the adapter waits for the server to answer a read before it drops the connection and connects again. |

### The manager login

Give the adapter a manager account of its own, with these rights and no others:

| To forward | The manager needs |
| --- | --- |
| `trades` | the right `see-trades` |
| `clients` | the right `user-details` |
| `accounts` | no right beyond being a manager |

Its **accounts pattern** decides which accounts, and so which trades, the
adapter sees: `*` for all of them. The adapter only reads: it needs no right
to trade, to move money or to change accounts. At start it names any right an
enabled type lacks; that type then waits, retrying once a minute, while the
others go on.

For trades the server's manager endpoint must offer the `orders-changed`
method; its `/api/manager/openrpc.json` lists the methods it has. Where it
offers `clients-changed` and `accounts-changed` too, clients and accounts
are followed as cheaply; a server released before them is followed by
reading those collections whole ([delivery.md](delivery.md), How changes are
found), and nothing needs configuring either way.

## `[webhook]` — where the events go

| Setting | Default | Meaning |
| --- | --- | --- |
| `url` | required, unless every event type has a `url` of its own | The endpoint: `https://…` or `http://…`. |
| `secret` | none | The signing secret: `whsec_` followed by at least 24 bytes in Base64. `ppd-webhook-adapter --generate-secret` prints a fresh one. The environment variable `PPD_WEBHOOK_ADAPTER_WEBHOOK_SECRET`, when set, is used instead. Without a secret the events are sent unsigned. |
| `timeout-seconds` | `30` | How long the endpoint has to answer one event. |
| `retry-min-seconds` | `1` | The pause before the first repeat of an event that was not answered 2xx; it doubles with each further failure. |
| `retry-max-seconds` | `300` | The longest pause between repeats. |
| `give-up-after-seconds` | never | After an event has been failing this long, it is written to `<type>.dead-letter.jsonl` in the state folder and the type moves on. Left out, the adapter repeats an event for as long as it takes and never skips one. |
| `tls-verify` | `true` | As for the server, for an `https://` endpoint. |
| `ca-file` | the system's | As for the server. Linux only. |

`[webhook.headers]` holds headers to add to every request, for an endpoint
that wants a token of its own:

```toml
[webhook.headers]
Authorization = "Bearer 3f1c…"
```

The adapter sets `Content-Type` and the three `webhook-` headers itself and
refuses those names here.

[delivery.md](delivery.md) describes the repeats, the order and the signature.

## `[events.<type>]` — what to forward

One table per event type to forward: `[events.trades]`, `[events.clients]`,
`[events.accounts]`. A type without a table is not forwarded, and at least one
is required. An empty table is enough.

| Setting | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | `false` switches the type off without removing its table. |
| `start` | `"now"` | What the **first** run sends. `"now"`: nothing that exists already, only what changes from then on. `"beginning"`: first a `reset` event and every record the server holds — every trade record ever written, every client, every account — then what changes. Later runs go on where the last one stopped, whatever this says. |
| `url` | `webhook.url` | An endpoint of its own for this type. |
| `min-interval-seconds` | `1` | Where a type is followed by reading its collection whole ([delivery.md](delivery.md), How changes are found): the least time between two such reads. The first change after a quiet moment is read at once; a burst of changes is read once per interval. A type followed by the server's change feed is read as soon as it changes. |

To send a type from the beginning *again*, stop the adapter, delete that
type's two files in the state folder (`<type>.json` and `<type>.progress`),
and start it with `start = "beginning"`.

## `[state]` — what the adapter remembers

| Setting | Default | Meaning |
| --- | --- | --- |
| `directory` | see below | The folder the adapter keeps its position and its undelivered events in. |

Without the setting, the folder is the one systemd made for the service
(`StateDirectory=`, which `install.sh` sets to `/var/lib/<service-name>`), or
else a folder named `state` beside the configuration file. The adapter creates
it. Keep it across restarts and upgrades, give each adapter its own, and see
[delivery.md](delivery.md) for what is in it.

## `[log]`

| Setting | Default | Meaning |
| --- | --- | --- |
| `level` | `"info"` | `debug` adds a line per delivered event; `warn` and `error` leave only trouble. |
| `file` | none | A file to log to besides standard error. It is set aside as `<file>.1` when it passes ten megabytes, so it never holds more than twenty. |

On a command line the log goes to standard error; under systemd, to the
journal (`journalctl -u ppd-webhook-adapter`). A Windows service has neither,
so it logs to `ppd-webhook-adapter.log` beside its configuration file unless
`file` names another.

## Command line

```
ppd-webhook-adapter [--config <file>]     run until stopped
ppd-webhook-adapter [--config <file>] --check
ppd-webhook-adapter --generate-secret
ppd-webhook-adapter --version
ppd-webhook-adapter --help
```

| Exit status | Meaning |
| --- | --- |
| 0 | Stopped when asked to; or the check passed. |
| 1 | Stopped on a failure it could not go on from, or the check failed. Safe to start again: it goes on from its state. |
| 2 | An argument it does not know. |
| 78 | The configuration cannot be used, or the state folder is another server's or another login's. Starting again will not help. |
