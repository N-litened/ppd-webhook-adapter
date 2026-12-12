# Delivery

What your endpoint can rely on, and what it has to do.

## In short

- One `POST` per event, with a JSON body. **Answer 2xx** once you have taken
  it; anything else — another status, no answer in time, no connection — and
  the same event is sent again.
- **At least once.** An event is repeated until it is answered 2xx, across
  restarts of the adapter too. A repeat carries the same `webhook-id`, so an
  event you have handled is one whose identifier you have seen.
- **In order within a type.** The next event of a type is sent only after the
  one before it was answered 2xx. `trade.*` events arrive in the order the
  trades changed, and so do `client.*` and `account.*`.
- **The types side by side.** Trades, clients and accounts are three
  independent queues, each with one request in flight at most. An endpoint
  that is slow or failing for one does not hold up the others, and no order
  holds between them.
- **Signed.** Every request carries a signature over its body that only the
  holder of the secret can make.
- **Nothing is lost while the adapter is away.** It remembers how far it got,
  and on its next start reads what changed since.

## Answering

Answer 2xx as soon as the event is safely yours — stored, or queued somewhere
that will not lose it — and do slow work afterwards. The adapter waits
`timeout-seconds` (30 by default) for the answer, and counts a late one as a
failure: the event comes again, while your first attempt may still be running.

The body of your answer is ignored. A redirect is not followed: a 3xx is a
failure like any other status outside 2xx.

## Repeats

An event that was not answered 2xx is sent again after a pause that starts at
`retry-min-seconds` (1) and doubles with each failure up to
`retry-max-seconds` (300), each pause shortened at random by up to half so
that senders failing together do not return together. An answer that carries
`Retry-After` in seconds — as a 429 or a 503 may — is given at least that
long, an hour at most.

By default this goes on **for as long as it takes**: the adapter never drops
an event, and never sends a later event of the type before an earlier one. An
endpoint that is down for a night receives everything, in order, when it is
back. The price is that one event your handler can never accept holds its
type's queue for good — so answer 2xx to an event you choose to ignore, and
keep 4xx and 5xx for "send it again".

If you would rather lose such an event than wait, set `give-up-after-seconds`:
an event that has been failing that long is appended to
`<type>.dead-letter.jsonl` in the state folder, one JSON object per line with
the event and the last failure, and the queue moves on. Nothing sends those
again; they are yours to inspect and replay.

## Handling an event twice

Repeats are part of the contract, not a fault: your 2xx can be lost on its way
back, or the adapter can be stopped between your answer and its note of it.
Two habits make them harmless, and either is enough:

- **Remember the identifiers.** Keep each `webhook-id` you have handled — in
  the same database transaction as the work itself — and answer 2xx at once to
  one you already hold. A few days of identifiers is plenty.
- **Make the work repeatable.** Every event carries the whole record as it
  stands, so "store this record under its key" gives the same result however
  often it runs. Only a side effect — an email, a payment — needs the
  identifier check.

## Order

Within a type, events arrive in the order the changes were made, one at a
time, so storing each record as it arrives leaves you with the server's
current state.

Between types there is no order. A deposit may reach you before the
`account.updated` that tells you its account exists, and an account before the
`client.updated` of its owner. Let a record refer to one you do not hold yet:
it arrives shortly. If your endpoint needs everything strictly one at a time,
send the three types to one handler that takes a lock — but the order between
types stays whatever it happens to be.

To send a type to an endpoint of its own, give its table a `url`
([configuration.md](configuration.md)).

## Checking the signature

The adapter signs as [Standard Webhooks](https://www.standardwebhooks.com)
prescribe, so the `standardwebhooks` library of your language checks it for
you. By hand:

1. Take the headers `webhook-id`, `webhook-timestamp` and `webhook-signature`,
   and the **raw bytes** of the body — before any JSON parsing, which would
   change them.
2. Refuse a `webhook-timestamp` (seconds since 1970) more than five minutes
   from your clock: it stops an old request from being replayed at you. Each
   attempt is stamped and signed anew.
3. Compute HMAC-SHA256 over `<webhook-id>.<webhook-timestamp>.<body>`, keyed
   with the secret's bytes: what follows `whsec_`, decoded from Base64.
4. Encode the result in Base64 and compare it, in constant time, with what
   follows `v1,` in `webhook-signature`. The header may hold several
   signatures separated by spaces; one that matches is enough.

In Python, with nothing but the standard library:

```python
import base64, hashlib, hmac, time

def verify(secret: str, headers, body: bytes) -> bool:
    message_id = headers["webhook-id"]
    timestamp = headers["webhook-timestamp"]
    if abs(time.time() - int(timestamp)) > 300:
        return False
    key = base64.b64decode(secret.removeprefix("whsec_"))
    signed = f"{message_id}.{timestamp}.".encode() + body
    expected = base64.b64encode(hmac.new(key, signed, hashlib.sha256).digest()).decode()
    return any(hmac.compare_digest(signature.partition(",")[2], expected)
               for signature in headers["webhook-signature"].split())
```

[`examples/webhook_handler.py`](../examples/webhook_handler.py) is a complete
handler around the same check.

Make a secret with `ppd-webhook-adapter --generate-secret`. Without one the
adapter sends unsigned events, which is right only when nobody else can reach
the endpoint — the same machine, or a private network. Over the internet use
`https://` and a secret both: TLS keeps the events private, the signature
proves who sent them.

## What the adapter remembers

The adapter keeps a small folder of state (`state/` beside its configuration,
or the service's state directory under systemd). For each type it holds:

- how far it has read — the server's revision where it follows a change
  feed, a fingerprint of every record where it reads a collection whole
  (below);
- the events it has read but not yet delivered, with their identifiers.

Both are written to disk before the first of those events is sent. So
whatever stops the adapter — a clean stop, a crash, a power cut — the next
start delivers what was pending under the identifiers it had, then asks the
server what changed since. No event is lost, and none is made twice.

Three consequences:

- **Keep the folder.** Without it the adapter starts over as on a first run:
  with `start = "now"` it skips what changed while it was away; with
  `start = "beginning"` it sends a `reset` and everything again.
- **One adapter per folder**, which it enforces: a second one pointed at the
  same folder refuses to start.
- **A folder belongs to one server and one login**, which it also enforces: a
  position on one server means nothing on another.

## How changes are found

The adapter keeps one WebSocket to the server's manager endpoint and
subscribes to the topics of the enabled types. When the server announces that
a topic changed, the adapter reads what did:

- **From the server's change feeds**, wherever it can. `orders-changed`,
  `clients-changed` and `accounts-changed` each answer "every record written
  since revision N, and the keys of those deleted". A read costs what
  changed, however large the server, and a record that changed several times
  between two reads is answered once, as it stands.
- **By reading a collection whole** where no feed serves: every client, or
  every account, compared with the fingerprints the adapter holds. A burst of
  changes costs one read, not one each — at most one per
  `min-interval-seconds` — but on a server with very many accounts each read
  is a large answer: give the type an endpoint that answers quickly, since no
  read happens while a delivery is pending. Two cases are followed so:
  - **a server released before `clients-changed` and `accounts-changed`**
    (its `/api/manager/openrpc.json` lists the methods it has). The adapter
    says so in its log, asks again on every new connection, and goes over to
    the feeds once the server has them, with no event lost and none repeated;
  - **the accounts of a manager whose accounts pattern is not `*`**. An
    account that leaves such a manager's scope was not deleted, so no feed
    names it; a whole read simply no longer holds it, and that is where its
    `account.deleted` comes from.

When the connection is lost the adapter connects again and reads every type,
since changes made meanwhile were announced to nobody. Events are therefore
delayed by an outage, never skipped.
