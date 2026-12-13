# Events

Every event is one HTTP `POST` to your endpoint, with a JSON body.

```http
POST /webhook HTTP/1.1
Content-Type: application/json
User-Agent: ppd-webhook-adapter/1.0.0
webhook-id: evt_01m9nfyyx55t9hgn8me67xbsrf
webhook-timestamp: 1797091457
webhook-signature: v1,K5oZfzN95Z9UVu1EsfQmfVNQhnkZ2pj9o9NDN/H/pI4=

{"id":"evt_01m9nfyyx55t9hgn8me67xbsrf","type":"trade.updated","timestamp":"2026-12-12T16:04:17.957Z","data":{...}}
```

## The envelope

| Key | Type | Meaning |
| --- | --- | --- |
| `id` | string | The event's identifier, the same as the `webhook-id` header. It never changes, however often the event is sent, and no two events share one: an event you have handled already is one whose `id` you have seen. |
| `type` | string | What happened: `trade.updated`, `client.deleted`, … (below). |
| `timestamp` | string | When the adapter learnt of the change: UTC, ISO 8601, to the millisecond. Not the moment of the change itself, which the record's own time fields tell. |
| `data` | object | The record the event is about, exactly as the server's manager API answers it. |

The headers `webhook-id`, `webhook-timestamp` and `webhook-signature` are
those of [Standard Webhooks](https://www.standardwebhooks.com);
[delivery.md](delivery.md) says how to check the signature.

## The types

There are three events for each kind of record, and they mean the same for
every kind:

| Type | `data` | What to do |
| --- | --- | --- |
| `<kind>.updated` | The whole record as it stands now. | Store it over whatever you hold under its key, or add it. |
| `<kind>.deleted` | The record's key alone. | Remove what you hold under that key. |
| `<kind>.reset` | `{}` | Remove every record of this kind you hold: the whole set follows as `updated` events. |

| Kind | Key | Types | The manager needs |
| --- | --- | --- | --- |
| A trade record | `ticket` | `trade.updated`, `trade.deleted`, `trade.reset` | the right `see-trades` |
| A client (a person) | `client` | `client.updated`, `client.deleted`, `client.reset` | the right `user-details` |
| A trading account | `account` | `account.updated`, `account.deleted`, `account.reset` | nothing more |

Things worth knowing before you write a handler:

- **`updated` is "store this", not "this was created".** The adapter does not
  say whether a record is new: a record changed twice between two looks is
  sent once, as it stands, and after a `reset` every record is sent again.
  Whether it is new to *you* is yours to tell — you either hold its key or you
  do not. The same goes for *what* changed: compare with what you hold.
- **An `updated` may repeat a record you already hold unchanged**: after a
  `reset`, and when the server wrote a record without changing anything it
  shows — an account whose password was set, say. Storing it again does no
  harm.
- **A `deleted` may name a key you do not hold**: while the records the
  server holds are first sent, one deleted there long before is still named
  once. Removing what is not there does no harm either.
- **`reset` is rare.** It opens a type started with `start = "beginning"`,
  and it follows a trading server restored from a backup, when records
  written after the backup no longer exist.
- **Answer 2xx to a type you do not know.** Later versions add types, and
  `--check` sends `adapter.test`. An event answered anything else is sent
  again, forever by default.
- **Tolerate a key and an enum value you do not know** in `data`. The trading
  server adds them without notice; it never removes or renames one.
- **The types arrive independently.** A trade may arrive before the account it
  names, and an account before its client: see [delivery.md](delivery.md).
- **What you receive is what the manager sees.** A manager whose accounts
  pattern selects some accounts yields events for those accounts and their
  trades alone. An account that leaves the manager's scope is an
  `account.deleted`, though it still exists on the server; its trades are not
  announced as deleted, and the trades of an account that enters the scope
  arrive only as each next changes. To mirror a whole server, log in as a
  manager whose accounts pattern is `*`.

Three conventions of the manager API hold throughout `data`:

- a field ending in `-sats` is an integer written as a **decimal string**:
  money in hundred-millionths of a currency unit, volume in hundred-millionths
  of a lot — `"100000000000"` is 1000.00, a volume of `"10000000"` is 0.1 lot.
  Keep it an integer or a decimal; never a float;
- a field ending in `-ms` is a UTC time in milliseconds since 1970;
- a value that does not exist is an absent key, never `null`.

The server's own description of every record is its OpenRPC document, served
without a login at `https://<your server>/api/manager/openrpc.json`, with the
guide to it at `/api/manager/protocol.md`. Where this page and that document
differ, the document is right: the adapter passes records through untouched.

## Trades

A trade record is a position, a pending order, or a balance or credit
operation. `trade.updated` is sent whenever one is written: a position opened,
changed, partly or wholly closed; a pending order placed, changed, cancelled,
filled or expired; a deposit, a withdrawal, a credit; the night's swap charged.
A move of prices writes no record, so an open position's floating profit does
not produce events.

An account's balance and credit move only by trade records — a position
closed, a balance or a credit operation — so the trade events are also how you
follow an account's money.

```json
{
  "id": "evt_01m9nfz0fdm6ggqhgtjxhkg4w8",
  "type": "trade.updated",
  "timestamp": "2026-12-12T16:04:19.565Z",
  "data": {
    "ticket": 10007,
    "account": 203,
    "cmd": "op-buy",
    "state": "ts-closed-normal",
    "symbol": "EURUSD",
    "volume-sats": "10000000",
    "open-time-ms": 1797091457978,
    "open-price": 1.1002,
    "close-time-ms": 1797091459523,
    "close-price": 1.105,
    "profit-sats": "4800000000",
    "commission-sats": "0",
    "swaps-sats": "0",
    "taxes-sats": "0",
    "open-conv-rate": 1.0,
    "close-conv-rate": 1.0,
    "margin-rate": 1.0,
    "price-digits": 5,
    "profit-digits": 2,
    "reason": "tr-reason-dealer",
    "comment": "webhook test"
  }
}
```

| Field | Type | Meaning |
| --- | --- | --- |
| `ticket` | integer | The record's number: its key. |
| `account` | integer | The trading account it belongs to. |
| `cmd` | string | What the record is: `op-buy`, `op-sell` — a position; `op-buy-limit`, `op-sell-limit`, `op-buy-stop`, `op-sell-stop` — a pending order; `op-balance` — a deposit or a withdrawal; `op-credit` — credit given or taken back. |
| `state` | string | Where the record is in its life. Still in the open book: `ts-open-normal`, `ts-open-remainder` (what a partial close left open), `ts-open-restored`. In the history: `ts-closed-normal`, `ts-closed-part` (the closed part of a partial close), `ts-closed-by` (closed against an opposite position), `ts-canceled` and `ts-expired` (a pending order). |
| `symbol` | string | The instrument. Absent on a balance or credit operation. |
| `volume-sats` | string | The volume, in hundred-millionths of a lot. |
| `open-time-ms`, `open-price` | integer, number | When and at what price the position was opened; for a pending order, when it was placed and the price it waits for. |
| `close-time-ms`, `close-price` | integer, number | When and at what price it left the open book. Absent while it is open. |
| `sl`, `tp` | number | The stop loss and the take profit, when set. |
| `expiration-ms` | integer | When a pending order expires, when it does. |
| `profit-sats` | string | The result in the account's currency: final on a closed record, the floating result of the moment the server answered on an open position. On `op-balance` and `op-credit`, the amount, negative when money leaves. |
| `commission-sats`, `swaps-sats`, `taxes-sats` | string | The commission, the swaps and the taxes charged to the record, in the account's currency. |
| `open-conv-rate`, `close-conv-rate` | number | The rates the server converted the profit currency into the account's at, at the open and at the close. |
| `margin-rate` | number | The rate the server converted the margin at. |
| `price-digits`, `profit-digits` | integer | How many decimals the instrument's prices and the account's money are shown with. |
| `reason` | string | Where the trade came from: `tr-reason-client`, `tr-reason-expert`, `tr-reason-dealer`, `tr-reason-signal`, `tr-reason-mobile`, `tr-reason-web`, `tr-reason-api`. |
| `activation` | string | What triggered the record's last automatic step, when one did: `activation-pending`, `activation-expiration`, `activation-sl`, `activation-tp`, `activation-stopout`. |
| `comment` | string | The record's comment. |
| `ticket-from`, `ticket-from-by` | integer | The ticket this record came from, as a remainder names the position it was split from; and the other ticket of the close by that made the record. |
| `open-execution`, `close-execution` | string | The identifiers of the server's decisions that opened and closed the record. |

Which fields a record carries depends on its `cmd` and `state`: a balance
operation has no symbol, volume or prices; an open position has no close time.

A deposit:

```json
{
  "id": "evt_01m9nfyyx55t9hgn8me67xbsrf",
  "type": "trade.updated",
  "timestamp": "2026-12-12T16:04:17.957Z",
  "data": {
    "ticket": 10006,
    "account": 203,
    "cmd": "op-balance",
    "state": "ts-closed-normal",
    "profit-sats": "1000000000000",
    "open-time-ms": 1797091457950,
    "close-time-ms": 1797091457950,
    "profit-digits": 2,
    "reason": "tr-reason-dealer",
    "comment": "deposit"
  }
}
```

`trade.deleted` — a trade record was deleted on the server:

```json
{
  "id": "evt_01m9nfz1xypbvn48xcby874dxk",
  "type": "trade.deleted",
  "timestamp": "2026-12-12T16:04:21.054Z",
  "data": { "ticket": 10007 }
}
```

`trade.reset` — forget every trade record; all of them follow:

```json
{
  "id": "evt_01m9ngny60k4t5rwt89re0knd9",
  "type": "trade.reset",
  "timestamp": "2026-12-12T16:16:50.883Z",
  "data": {}
}
```

## Clients

A client is a person: their name, contacts and verification status. A person
owns any number of trading accounts, each of which names them in its `client`.
`client.updated` is sent when a person is added or anything about them
changes.

```json
{
  "id": "evt_01m9nfywvhf66qz66g7ckwm14m",
  "type": "client.updated",
  "timestamp": "2026-12-12T16:04:15.857Z",
  "data": {
    "client": 203,
    "name": "Alice Martin",
    "email": "alice@example.com",
    "phone": "+33 1 23 45 67 89",
    "country": "France",
    "region": "",
    "city": "Paris",
    "zip-code": "75001",
    "address": "1 rue de Rivoli",
    "id-document": "",
    "lead-source": "",
    "status-label": "",
    "reg-date-ms": 1797091455000,
    "kyc-status": "kyc-none"
  }
}
```

| Field | Type | Meaning |
| --- | --- | --- |
| `client` | integer | The person's number: the key. |
| `name` | string | Their name. |
| `email` | string | Their email address. A non-blank address is one person's alone on a server. |
| `phone`, `country`, `region`, `city`, `zip-code`, `address` | string | Their contacts. |
| `id-document` | string | The identity document they named. |
| `lead-source`, `status-label` | string | The broker's own notes on where the person came from and what they are. |
| `reg-date-ms` | integer | When they registered. |
| `kyc-status` | string | The verification decision: `kyc-none`, `kyc-verified` or `kyc-rejected`. |
| `kyc-time-ms`, `kyc-actor` | integer | When that decision was made, and the manager who made it; absent until one is. |

`client.deleted` carries `{ "client": 203 }`. A deleted person's accounts are
not deleted with them: each loses its owner, which arrives as its own
`account.updated`.

## Accounts

A trading account: the group that sets its trading conditions, its leverage,
whether it may trade, and the person it belongs to. `account.updated` is sent
when an account is created or any of these changes. The account's money is not
part of this record: it moves by trade records, which the trade events carry.

```json
{
  "id": "evt_01m9nfyxe0hay8w149pshk95cc",
  "type": "account.updated",
  "timestamp": "2026-12-12T16:04:16.448Z",
  "data": {
    "account": 203,
    "client": 203,
    "group": "demo",
    "leverage": 100,
    "enable": true,
    "enable-read-only": false,
    "enable-change-password": true,
    "alias": "",
    "comment": "",
    "color": 0
  }
}
```

| Field | Type | Meaning |
| --- | --- | --- |
| `account` | integer | The account's number, which its owner logs in with: the key. |
| `client` | integer | The person it belongs to. Absent on an account nobody owns. |
| `group` | string | The client group, which sets its trading conditions and currency. |
| `leverage` | integer | The leverage, as in 1:100. |
| `enable` | boolean | Whether the account is enabled. Nothing happens on a disabled account. |
| `enable-read-only` | boolean | Whether the account is barred from trading while everything else goes on. |
| `enable-change-password` | boolean | Whether its owner may change its password. |
| `alias`, `comment` | string | The broker's own name for the account and note on it. |
| `color` | integer | The colour the broker's workstation shows it in. |
| `agent-account` | integer | The introducing account that earns commission on its trades, when one does. |
| `commission-scheme` | string | The commission scheme this account earns by as an introducer, when it has one. |

`account.deleted` carries `{ "account": 203 }`.

## The test event

`ppd-webhook-adapter --check` posts one event to each endpoint and reports
what it answered:

```json
{
  "id": "evt_01m9nfy9zr5m3w0c2k8v7x1q4d",
  "type": "adapter.test",
  "timestamp": "2026-12-12T16:03:56.585Z",
  "data": { "message": "A test event of ppd-webhook-adapter --check" }
}
```
