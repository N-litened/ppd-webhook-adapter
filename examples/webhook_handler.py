#!/usr/bin/env python3
"""An example webhook handler for ppd-webhook-adapter.

Run it beside the adapter to see that events arrive:

    python3 examples/webhook_handler.py --secret whsec_...

and point the adapter at it:

    [webhook]
    url = "http://127.0.0.1:8000/webhook"
    secret = "whsec_..."          # the same secret

It needs nothing but Python 3.8 or later. It shows the four things a real
handler does:

1. verify the signature over the raw body, before reading the body as JSON;
2. skip an event it has already handled (the adapter delivers at least once,
   and a repeat carries the same `webhook-id`);
3. act on the event's `type`, and answer 2xx to a type it does not know;
4. answer 2xx quickly — the adapter sends the next event of the same type only
   after this one is answered, and repeats this one until it is.

`--fail-rate 0.3` answers 500 to three events in ten, to watch the adapter
repeat them.
"""

import argparse
import base64
import hashlib
import hmac
import json
import os
import random
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def verify_signature(secret: str, headers, body: bytes, tolerance_s: int = 300) -> None:
    """Raises ValueError unless the request is signed with `secret`.

    The signature is the one Standard Webhooks define
    (https://www.standardwebhooks.com): HMAC-SHA256, keyed with the bytes the
    secret holds in Base64 after "whsec_", over "<id>.<timestamp>.<body>".
    The `standardwebhooks` package of your language does the same.
    """
    message_id = headers.get("webhook-id")
    timestamp = headers.get("webhook-timestamp")
    signatures = headers.get("webhook-signature")
    if not (message_id and timestamp and signatures):
        raise ValueError("a webhook-id, webhook-timestamp or webhook-signature header is missing")
    if not timestamp.isdigit() or abs(time.time() - int(timestamp)) > tolerance_s:
        raise ValueError("the timestamp is too far from now")
    key = base64.b64decode(secret[len("whsec_"):] if secret.startswith("whsec_") else secret)
    signed = message_id.encode() + b"." + timestamp.encode() + b"." + body
    expected = base64.b64encode(hmac.new(key, signed, hashlib.sha256).digest()).decode()
    # The header may carry several signatures, separated by spaces, while a
    # secret is being rotated: one of them matching is enough.
    for signature in signatures.split():
        version, _, value = signature.partition(",")
        if version == "v1" and hmac.compare_digest(value, expected):
            return
    raise ValueError("the signature does not match")


def describe(event: dict) -> str:
    """One line about an event, for the console."""
    kind, data = event.get("type", ""), event.get("data", {})
    if kind == "trade.updated":
        if data.get("cmd") in ("op-balance", "op-credit"):
            return (f"account {data.get('account')}: {data.get('cmd')} of {sats(data.get('profit-sats'))}"
                    f" (ticket {data.get('ticket')}, \"{data.get('comment', '')}\")")
        return (f"account {data.get('account')}: ticket {data.get('ticket')} {data.get('cmd')}"
                f" {sats(data.get('volume-sats'))} {data.get('symbol')} at {data.get('open-price')},"
                f" {data.get('state')}, profit {sats(data.get('profit-sats'))}")
    if kind == "trade.deleted":
        return f"ticket {data.get('ticket')} is gone"
    if kind == "client.updated":
        return f"client {data.get('client')}: {data.get('name')} <{data.get('email')}>, {data.get('kyc-status')}"
    if kind == "client.deleted":
        return f"client {data.get('client')} is gone"
    if kind == "account.updated":
        return (f"account {data.get('account')}: group {data.get('group')}, leverage 1:{data.get('leverage')},"
                f" {'enabled' if data.get('enable') else 'disabled'}, client {data.get('client')}")
    if kind == "account.deleted":
        return f"account {data.get('account')} is gone"
    if kind.endswith(".reset"):
        return "forget every record of this kind: the whole set follows"
    return json.dumps(data)


def sats(value) -> str:
    """A `-sats` field — a decimal string of hundred-millionths — as a number.

    Money is never a float in a real handler: keep the integer, or a Decimal.
    """
    if value is None:
        return "-"
    number = int(value)
    sign, number = ("-" if number < 0 else ""), abs(number)
    return f"{sign}{number // 10**8}.{number % 10**8:08d}".rstrip("0").rstrip(".")


def say(line: str) -> None:
    """Prints one whole line: event types arrive in parallel, each on a thread of its own."""
    with say.lock:
        print(line, flush=True)


say.lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"  # keeps the adapter's connection open between events
    secret = ""
    fail_rate = 0.0
    seen = set()  # a real handler keeps these where its data is, in the same transaction

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.secret:
            try:
                verify_signature(self.secret, self.headers, body)
            except ValueError as error:
                say(f"REFUSED  {error}")
                return self.answer(401)
        event_id = self.headers.get("webhook-id", "")
        try:
            event = json.loads(body)
        except ValueError:
            return self.answer(400)
        if random.random() < self.fail_rate:
            say(f"FAILING  {event.get('type')} {event_id} on purpose")
            return self.answer(500)
        if event_id in self.seen:
            say(f"REPEATED {event.get('type')} {event_id}: already handled")
            return self.answer(204)
        self.seen.add(event_id)
        say(f"{event.get('timestamp')}  {event.get('type'):16}  {describe(event)}")
        self.answer(204)

    def answer(self, status: int):
        self.send_response(status)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *args):  # the lines above say enough
        pass


def main():
    parser = argparse.ArgumentParser(description="An example webhook handler for ppd-webhook-adapter.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8000)
    parser.add_argument("--secret", default=os.environ.get("WEBHOOK_SECRET", ""),
                        help="the adapter's webhook.secret; without it signatures are not checked")
    parser.add_argument("--fail-rate", type=float, default=0.0,
                        help="the share of events to answer 500 to, to watch them repeated")
    arguments = parser.parse_args()
    Handler.secret, Handler.fail_rate = arguments.secret, arguments.fail_rate
    server = ThreadingHTTPServer((arguments.host, arguments.port), Handler)
    print(f"Listening on http://{arguments.host}:{arguments.port}/ —"
          f" signatures {'checked' if arguments.secret else 'NOT checked (no --secret)'}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        sys.exit(0)


if __name__ == "__main__":
    main()
