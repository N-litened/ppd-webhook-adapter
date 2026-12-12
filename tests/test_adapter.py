#!/usr/bin/env python3
"""The adapter's tests: the built program, a mock trading server and an
endpoint that records what it is sent.

    python3 tests/test_adapter.py --adapter build/ppd-webhook-adapter
    python3 tests/test_adapter.py --adapter build/ppd-webhook-adapter -k restart

Needs the `websockets` package; the TLS tests also need the `openssl` command
and are skipped without it. `--trust-ca` (Windows, as an administrator) puts
the tests' throwaway certificate authority into the machine's root store for
the length of the run, so that TLS is tested with verification on.
"""

import argparse
import json
import os
import shutil
import signal
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "examples"))

from mock_server import MockServer, sample_account, sample_client, sample_trade  # noqa: E402
from webhook_handler import verify_signature  # noqa: E402

SECRET = "whsec_MfKQ9r8GKYqrTwjUPD8ILPZIo2LaLaSw"
WINDOWS = sys.platform == "win32"
OPTIONS = None  # the command line, set in main


def wait_for(condition, what, timeout=15.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = condition()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError(f"timed out waiting for {what}")


class Receiver:
    """A webhook endpoint that records every request and answers as told."""

    def __init__(self, ssl_context=None):
        self.requests = []  # every attempt: {"event", "headers", "status", "time"}
        self.respond = lambda event: 204  # the status, or (status, headers)
        self.secret = SECRET
        receiver = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                event = json.loads(body)
                if receiver.secret:
                    verify_signature(receiver.secret, self.headers, body)
                answer = receiver.respond(event)
                status, headers = answer if isinstance(answer, tuple) else (answer, {})
                receiver.requests.append({"event": event, "headers": dict(self.headers.items()),
                                          "path": self.path, "status": status, "time": time.monotonic()})
                self.send_response(status)
                for name, value in headers.items():
                    self.send_header(name, value)
                self.send_header("Content-Length", "0")
                self.end_headers()

            def log_message(self, *args):
                pass

        class Server(ThreadingHTTPServer):
            daemon_threads = True

            def handle_error(self, request, client_address):
                # An adapter that was killed, or refused a certificate, drops its connection.
                if not isinstance(sys.exc_info()[1], (ConnectionError, ssl.SSLError)):
                    super().handle_error(request, client_address)

        self.server = Server(("127.0.0.1", 0), Handler)
        self.scheme = "http"
        if ssl_context:
            self.server.socket = ssl_context.wrap_socket(self.server.socket, server_side=True)
            self.scheme = "https"
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def stop(self):
        self.server.shutdown()
        self.server.server_close()

    def delivered(self, prefix=""):
        """The events answered 2xx, in the order they were."""
        return [request["event"] for request in self.requests
                if 200 <= request["status"] < 300 and request["event"]["type"].startswith(prefix)]

    def types(self, prefix=""):
        return [event["type"] for event in self.delivered(prefix)]


class Scene:
    """One test's world: a mock server, an endpoint, a folder and the adapter."""

    def __init__(self, tls=None):
        self.directory = Path(tempfile.mkdtemp(prefix="ppd-webhook-adapter-test-"))
        self.tls = tls
        self.server = MockServer(ssl_context=tls.server_context() if tls else None)
        self.server.start()
        self.receiver = Receiver(ssl_context=tls.server_context() if tls else None)
        self.process = None
        self.events = {"trades": {}, "clients": {}, "accounts": {}}
        self.webhook = {}
        self.server_settings = {}
        self.log = self.directory / "adapter.log"

    def config(self):
        def value(v):
            return json.dumps(v)  # a JSON string, number or boolean is a TOML one too

        def table(name, settings):
            return [f"[{name}]"] + [f"{key} = {value(v)}" for key, v in settings.items()] + [""]

        host = "localhost" if self.tls else "127.0.0.1"
        server = {"url": f"{'wss' if self.tls else 'ws'}://{host}:{self.server.port}/api/manager", "login": 100,
                  "password": "secret", "ping-interval-seconds": 1, **self.server_settings}
        webhook = {"url": f"{self.receiver.scheme}://{host}:{self.receiver.port}/hook", "secret": SECRET,
                   "retry-min-seconds": 0.1, "retry-max-seconds": 0.4, **self.webhook}
        lines = table("server", server) + table("webhook", webhook)
        for name, settings in self.events.items():
            lines += table(f"events.{name}", {"min-interval-seconds": 0, **settings})
        lines += table("log", {"level": "debug"})
        return "\n".join(lines)

    def start(self, *arguments, wait=True):
        (self.directory / "adapter.toml").write_text(self.config(), encoding="utf-8")
        command = OPTIONS.launcher + [OPTIONS.adapter, "--config", str(self.directory / "adapter.toml"),
                                      *arguments]
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if WINDOWS else 0
        self.process = subprocess.Popen(command, stdout=open(self.log, "ab"), stderr=subprocess.STDOUT,
                                        creationflags=flags)
        if wait and not arguments:
            wait_for(lambda: self.server.called("subscribe") and "logged in" in self.output()
                     or "session resumed" in self.output(), "the adapter to log in")
        return self.process

    def stop(self):
        """Asks the adapter to stop as Ctrl+C or its service manager would."""
        if OPTIONS.launcher:  # under Wine no signal reaches the program
            return self.kill()
        self.process.send_signal(signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM)
        code = self.process.wait(20)
        self.process = None
        return code

    def kill(self):
        self.process.kill()
        self.process.wait(20)
        self.process = None

    def output(self):
        return self.log.read_text(encoding="utf-8", errors="replace") if self.log.exists() else ""

    def close(self):
        if self.process and self.process.poll() is None:
            self.kill()
        self.receiver.stop()
        self.server.stop()
        shutil.rmtree(self.directory, ignore_errors=True)


class Tls:
    """A throwaway certificate authority and a certificate for localhost."""

    def __init__(self):
        self.directory = Path(tempfile.mkdtemp(prefix="ppd-webhook-adapter-tls-"))
        run = lambda *command: subprocess.run(command, cwd=self.directory, check=True, capture_output=True)
        run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-keyout", "ca.key",
            "-out", "ca.pem", "-subj", "/CN=ppd-webhook-adapter test authority",
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign")
        run("openssl", "req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key", "-out", "server.csr",
            "-subj", "/CN=localhost")
        (self.directory / "extensions").write_text(
            "subjectAltName=DNS:localhost,IP:127.0.0.1\nextendedKeyUsage=serverAuth\n")
        run("openssl", "x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
            "-CAcreateserial", "-days", "2", "-out", "server.pem", "-extfile", "extensions")
        self.ca = self.directory / "ca.pem"
        self.trusted = False

    def server_context(self):
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(self.directory / "server.pem", self.directory / "server.key")
        return context

    def trust(self):
        subprocess.run(["certutil", "-addstore", "-f", "Root", str(self.ca)], check=True, capture_output=True)
        self.trusted = True

    def close(self):
        if self.trusted:
            subprocess.run(["certutil", "-delstore", "Root", "ppd-webhook-adapter test authority"],
                           capture_output=True)
        shutil.rmtree(self.directory, ignore_errors=True)


# -- the tests ---------------------------------------------------------------

def first_reads(scene, clients="clients-changed", accounts="accounts-changed"):
    """Whether each type has asked the server where it stands."""
    return all(scene.server.called(method) for method in ("orders-changed", clients, accounts))


def test_forwards_what_changes(scene):
    scene.server.put_trade(sample_trade(1), announce=False)
    scene.server.put_client(sample_client(101), announce=False)
    scene.server.put_account(sample_account(101, client=101), announce=False)
    scene.start()
    wait_for(lambda: first_reads(scene), "the first reads")
    time.sleep(0.3)
    assert scene.receiver.requests == [], "started from now, what was there already is no event"

    scene.server.put_trade(sample_trade(2))
    scene.server.put_client(sample_client(102, name="Zoë Müller"))
    scene.server.put_account(sample_account(102, client=102))
    wait_for(lambda: len(scene.receiver.delivered()) == 3, "three events")
    events = {event["type"]: event for event in scene.receiver.delivered()}
    assert events["trade.updated"]["data"] == sample_trade(2)
    assert events["client.updated"]["data"] == sample_client(102, name="Zoë Müller"), "a person, without the count"
    assert events["account.updated"]["data"] == sample_account(102, client=102), "the account alone"

    request = scene.receiver.requests[0]
    headers = {name.lower(): value for name, value in request["headers"].items()}
    assert request["path"] == "/hook"
    assert headers["webhook-id"] == request["event"]["id"] and request["event"]["id"].startswith("evt_")
    assert abs(int(headers["webhook-timestamp"]) - time.time()) < 30
    assert headers["webhook-signature"].startswith("v1,")
    assert headers["content-type"] == "application/json"
    assert headers["user-agent"].startswith("ppd-webhook-adapter/")
    assert request["event"]["timestamp"].endswith("Z")

    # A change of the same record is one more event, and an account moving to
    # another person is the account's event alone.
    scene.server.put_trade(sample_trade(2, state="ts-closed-normal"))
    scene.server.put_account(sample_account(102, client=101))
    wait_for(lambda: len(scene.receiver.delivered()) == 5, "two more events")
    assert scene.receiver.types("client") == ["client.updated"]
    assert scene.receiver.delivered("trade")[-1]["data"]["state"] == "ts-closed-normal"

    # Each type asked the server what changed since a revision, and nothing
    # read a whole collection.
    for method in ("orders-changed", "clients-changed", "accounts-changed"):
        asked = scene.server.called(method)
        assert all("since-revision" in params for params in asked), method
        assert asked[-1]["since-revision"] >= asked[0]["since-revision"], method
    assert scene.server.called("orders-changed")[-1]["since-revision"] > \
        scene.server.called("orders-changed")[0]["since-revision"], "each read goes on from the last answer"
    assert not scene.server.called("clients-all") and not scene.server.called("clients-all-users")


def test_starts_from_the_beginning_when_asked(scene):
    for name in scene.events:
        scene.events[name]["start"] = "beginning"
    for ticket in (3, 1, 2):
        scene.server.put_trade(sample_trade(ticket), announce=False)
    for client in (20, 3, 100):
        scene.server.put_client(sample_client(client), announce=False)
        scene.server.put_account(sample_account(client, client=client), announce=False)
    # Deleted before the start: nothing a receiver that holds nothing is told.
    scene.server.put_trade(sample_trade(9), announce=False)
    scene.server.remove_trade(9, announce=False)
    scene.server.put_account(sample_account(9), announce=False)
    scene.server.delete_account(9, announce=False)
    scene.start()
    wait_for(lambda: len(scene.receiver.delivered()) == 12, "everything that exists")
    time.sleep(0.3)
    assert scene.receiver.types("trade") == ["trade.reset"] + ["trade.updated"] * 3
    assert scene.receiver.types("account") == ["account.reset"] + ["account.updated"] * 3
    assert [event["data"].get("ticket") for event in scene.receiver.delivered("trade")] == [None, 1, 2, 3]
    assert [event["data"].get("client") for event in scene.receiver.delivered("client")] == [None, 3, 20, 100]
    assert [event["data"].get("account") for event in scene.receiver.delivered("account")] == [None, 3, 20, 100]

    # The second run goes on from where the first stopped.
    scene.stop()
    scene.server.put_trade(sample_trade(4), announce=False)
    scene.start()
    wait_for(lambda: len(scene.receiver.delivered()) == 13, "the trade written meanwhile")
    assert scene.receiver.delivered()[-1]["data"]["ticket"] == 4


def test_says_what_was_deleted(scene):
    scene.server.put_trade(sample_trade(1), announce=False)
    scene.server.put_client(sample_client(101), announce=False)
    scene.server.put_account(sample_account(101, client=101), announce=False)
    scene.start()
    wait_for(lambda: first_reads(scene), "the first reads")
    scene.server.remove_trade(1)
    scene.server.delete_client(101)
    scene.server.delete_account(101)
    wait_for(lambda: len(scene.receiver.delivered()) == 3, "three deletions")
    events = {event["type"]: event["data"] for event in scene.receiver.delivered()}
    assert events == {"trade.deleted": {"ticket": 1}, "client.deleted": {"client": 101},
                      "account.deleted": {"account": 101}}


def test_repeats_an_event_until_2xx_and_keeps_the_order(scene):
    refusals = {"left": 4}

    def respond(event):
        if event["type"].startswith("trade") and refusals["left"] > 0:
            refusals["left"] -= 1
            return 500
        return 200

    scene.receiver.respond = respond
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.requests) >= 2, "the first attempts")
    scene.server.put_trade(sample_trade(2))
    scene.server.put_client(sample_client(101))
    wait_for(lambda: scene.receiver.types("client") == ["client.updated"], "the client event")
    assert scene.receiver.types("trade") == [], "another type is delivered while trades wait"
    wait_for(lambda: len(scene.receiver.delivered("trade")) == 2, "both trades")

    attempts = [request for request in scene.receiver.requests if request["event"]["type"] == "trade.updated"]
    tickets = [request["event"]["data"]["ticket"] for request in attempts]
    assert tickets == [1, 1, 1, 1, 1, 2], f"the second trade is not sent before the first is taken: {tickets}"
    assert len({request["event"]["id"] for request in attempts[:5]}) == 1, "a repeat carries the same id"
    assert len({request["headers"]["webhook-id"] for request in attempts[:5]}) == 1
    assert "delivered after 4 failed attempt(s)" in scene.output()


def test_waits_as_long_as_retry_after_says(scene):
    answers = iter([(429, {"Retry-After": "2"})])
    scene.receiver.respond = lambda event: next(answers, 204)
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the delivery")
    first, second = scene.receiver.requests
    assert 1.9 < second["time"] - first["time"] < 6, "the endpoint's own wait is kept"


def test_a_restart_loses_nothing_and_repeats_under_the_same_id(scene):
    scene.receiver.respond = lambda event: 503
    scene.start()
    for ticket in (1, 2, 3):
        scene.server.put_trade(sample_trade(ticket), announce=False)
    scene.server.announce(["trades"])
    wait_for(lambda: len(scene.receiver.requests) >= 2, "attempts that fail")
    scene.kill()  # no chance to save anything
    refused = scene.receiver.requests[0]["event"]
    assert refused["data"]["ticket"] == 1

    # The server moves on while the adapter is away.
    scene.server.put_trade(sample_trade(4), announce=False)
    scene.receiver.respond = lambda event: 204
    scene.start()
    wait_for(lambda: len(scene.receiver.delivered()) == 4, "every trade")
    delivered = scene.receiver.delivered()
    assert [event["data"]["ticket"] for event in delivered] == [1, 2, 3, 4]
    assert delivered[0]["id"] == refused["id"], "the event made before the crash is the one delivered after"
    assert len({event["id"] for event in delivered}) == 4

    # And a clean stop in the middle of a batch goes on where it stopped.
    scene.receiver.respond = lambda event: 204 if event["data"]["ticket"] == 5 else 503
    for ticket in (5, 6, 7):
        scene.server.put_trade(sample_trade(ticket), announce=False)
    scene.server.announce(["trades"])
    wait_for(lambda: len(scene.receiver.delivered()) == 5, "the first of three")
    wait_for(lambda: scene.receiver.requests[-1]["status"] == 503, "the second refused")
    scene.stop()
    scene.receiver.respond = lambda event: 204
    scene.start()
    wait_for(lambda: {6, 7} <= {event["data"]["ticket"] for event in scene.receiver.delivered()}, "the other two")
    tickets = [event["data"]["ticket"] for event in scene.receiver.delivered()]
    if OPTIONS.launcher:
        # The stop was a kill, after which the event of the last moment may
        # come again — under the identifier it had.
        assert tickets in ([1, 2, 3, 4, 5, 6, 7], [1, 2, 3, 4, 5, 5, 6, 7])
        assert len({event["id"] for event in scene.receiver.delivered()}) == 7
    else:
        assert tickets == [1, 2, 3, 4, 5, 6, 7]


def test_reconnects_and_resumes_its_session(scene):
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the first trade")
    scene.server.drop_connections()
    # Written while nobody listens: no delta ever announces these.
    scene.server.put_trade(sample_trade(2), announce=False)
    scene.server.put_client(sample_client(101), announce=False)
    wait_for(lambda: len(scene.receiver.delivered()) == 3, "what changed while disconnected", 30)
    assert len(scene.server.called("login")) == 1, "one login"
    assert len(scene.server.called("resume")) == 1, "and a resume with its token"
    assert "session resumed" in scene.output()

    # A session the server no longer knows is replaced by a new login.
    scene.server.tokens.clear()
    scene.server.drop_connections()
    scene.server.put_trade(sample_trade(3), announce=False)
    wait_for(lambda: len(scene.receiver.delivered()) == 4, "the trade after the second reconnect", 30)
    assert len(scene.server.called("login")) == 2


def test_reads_everything_again_after_the_server_was_restored(scene):
    scene.start()
    scene.server.put_trade(sample_trade(1))
    scene.server.put_trade(sample_trade(2))
    wait_for(lambda: len(scene.receiver.delivered()) == 2, "two trades")
    scene.server.put_account(sample_account(101))
    wait_for(lambda: len(scene.receiver.delivered()) == 3, "and an account")
    # A backup from before all three is restored: the counter goes back, and
    # what was written since comes back as other records.
    scene.server.restore(50)
    scene.server.put_trade(sample_trade(7), announce=False)
    scene.server.put_account(sample_account(102), announce=False)
    scene.server.drop_connections()
    wait_for(lambda: len(scene.receiver.delivered()) == 8, "each type reset, and what the backup holds", 30)
    assert scene.receiver.types("trade")[2:] == ["trade.reset", "trade.updated"]
    assert scene.receiver.delivered("trade")[-1]["data"]["ticket"] == 7
    assert scene.receiver.types("account")[1:] == ["account.reset", "account.updated"]
    assert scene.receiver.delivered("account")[-1]["data"]["account"] == 102
    assert scene.receiver.types("client") == ["client.reset"]


def test_reads_a_long_history_in_parts(scene):
    scene.events["trades"]["start"] = "beginning"
    scene.events.pop("clients")
    scene.events.pop("accounts")
    for ticket in range(1, 2301):
        scene.server.put_trade(sample_trade(ticket), announce=False)
    scene.start()
    wait_for(lambda: len(scene.receiver.delivered()) == 2301, "2300 trades", 120)
    assert [event["data"].get("ticket") for event in scene.receiver.delivered()] == [None] + list(range(1, 2301))
    assert len(scene.server.called("orders-changed")) >= 3
    assert scene.server.called("subscribe")[0]["topics"] == ["trades"]


def test_sets_an_event_aside_when_told_to_give_up(scene):
    scene.webhook["give-up-after-seconds"] = 1
    scene.receiver.respond = lambda event: 400 if event["data"]["ticket"] == 1 else 204
    scene.start()
    scene.server.put_trade(sample_trade(1))
    scene.server.put_trade(sample_trade(2))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the second trade")
    assert scene.receiver.delivered()[0]["data"]["ticket"] == 2
    lines = (scene.directory / "state" / "trades.dead-letter.jsonl").read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    kept = json.loads(lines[0])
    assert kept["event"]["data"]["ticket"] == 1 and kept["reason"] == "HTTP 400"


def test_goes_on_when_a_right_is_missing(scene):
    scene.server.rights["user-details"] = False
    for method in ("clients-changed", "clients-all"):
        scene.server.refuse[method] = (-32001, "permission-denied", "Permission denied")
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the trade")
    assert 'lacks the right "user-details"' in scene.output()


def test_follows_an_earlier_server_by_reading_whole_collections(scene):
    scene.server.feeds = False  # a release without clients-changed and accounts-changed
    scene.server.put_client(sample_client(101), announce=False)
    scene.server.put_account(sample_account(101, client=101), announce=False)
    scene.start()
    wait_for(lambda: first_reads(scene, "clients-all", "clients-all-users"), "the first reads")
    time.sleep(0.3)
    assert scene.receiver.requests == [], "started from now, what was there already is no event"
    scene.server.put_client(sample_client(102))
    scene.server.put_account(sample_account(102, client=102))
    scene.server.put_account(sample_account(101, client=101, leverage=50))
    wait_for(lambda: len(scene.receiver.delivered()) == 3, "what changed")
    assert scene.receiver.delivered("client")[0]["data"] == sample_client(102), "a person, without the count"
    assert sorted(event["data"]["account"] for event in scene.receiver.delivered("account")) == [101, 102]
    scene.server.delete_client(101)
    scene.server.delete_account(101)
    wait_for(lambda: len(scene.receiver.delivered()) == 5, "two deletions")
    assert {event["type"]: event["data"] for event in scene.receiver.delivered()[3:]} == {
        "client.deleted": {"client": 101}, "account.deleted": {"account": 101}}
    assert "this server has no clients-changed yet" in scene.output()
    assert "this server has no accounts-changed yet" in scene.output()


def test_goes_over_to_the_change_feeds_once_the_server_has_them(scene):
    scene.server.feeds = False
    scene.server.put_account(sample_account(101), announce=False)
    scene.start()
    scene.server.put_account(sample_account(102))
    scene.server.put_client(sample_client(102))
    wait_for(lambda: len(scene.receiver.delivered()) == 2, "an account and a client, read whole")
    # The server is upgraded: it restarts, and things change meanwhile.
    scene.server.feeds = True
    scene.server.put_account(sample_account(101, leverage=50), announce=False)
    scene.server.delete_account(102, announce=False)
    scene.server.put_client(sample_client(103), announce=False)
    scene.server.drop_connections()
    wait_for(lambda: len(scene.receiver.delivered()) == 5, "what changed across the upgrade", 30)
    assert sorted((event["type"], event["data"].get("account", event["data"].get("client")))
                  for event in scene.receiver.delivered()[2:]) == [
        ("account.deleted", 102), ("account.updated", 101), ("client.updated", 103)]
    # From here on the feeds are asked, and no collection is read whole.
    wait_for(lambda: scene.server.called("accounts-changed") and scene.server.called("clients-changed"),
             "the feeds to be asked")
    whole_reads = len(scene.server.called("clients-all-users")) + len(scene.server.called("clients-all"))
    scene.server.put_account(sample_account(104))
    scene.server.put_client(sample_client(104))
    wait_for(lambda: len(scene.receiver.delivered()) == 7, "an account and a client by the feeds")
    time.sleep(0.3)
    assert len(scene.server.called("clients-all-users")) + len(scene.server.called("clients-all")) == whole_reads
    assert not [kind for kind in scene.receiver.types() if kind.endswith(".reset")], "and nobody starts over"
    assert len(scene.receiver.delivered()) == 7, "nothing is sent twice"


def test_starts_a_type_over_when_its_change_feed_is_gone(scene):
    scene.start()
    scene.server.put_account(sample_account(101))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "an account by the feed")
    # A release without the feed is put back: what the receiver holds can be
    # compared with nothing, so it is sent the accounts again.
    scene.server.feeds = False
    scene.server.put_account(sample_account(102), announce=False)
    scene.server.drop_connections()
    wait_for(lambda: len(scene.receiver.delivered("account")) == 4, "the accounts again", 30)
    assert scene.receiver.types("account")[1:] == ["account.reset", "account.updated", "account.updated"]


def test_a_manager_of_some_accounts_is_told_which_left_its_scope(scene):
    scene.server.rights["accounts-pattern"] = "demo"
    scene.server.scope = lambda account: account["group"] == "demo"
    scene.server.put_account(sample_account(101), announce=False)
    scene.server.put_account(sample_account(102, group="vip"), announce=False)
    scene.start()
    wait_for(lambda: first_reads(scene, "clients-changed", "clients-all-users"), "the first reads")
    # One account moves out of the manager's scope and one into it. Neither
    # was deleted, so only a whole read shows the first is gone.
    scene.server.put_account(sample_account(101, group="vip"))
    scene.server.put_account(sample_account(102))
    wait_for(lambda: len(scene.receiver.delivered()) == 2, "the account that left and the one that came")
    assert {event["type"]: event["data"]["account"] for event in scene.receiver.delivered()} == {
        "account.deleted": 101, "account.updated": 102}
    assert not scene.server.called("accounts-changed"), "the accounts are read whole"
    assert not scene.server.called("clients-all"), "and the people, whom no scope bounds, by their feed"


def test_sends_each_type_where_it_is_told(scene):
    other = Receiver()
    try:
        scene.events["clients"]["url"] = f"http://127.0.0.1:{other.port}/people"
        scene.webhook["headers"] = {}
        scene.start()
        scene.server.put_trade(sample_trade(1))
        scene.server.put_client(sample_client(101))
        wait_for(lambda: scene.receiver.types() == ["trade.updated"], "the trade at the first endpoint")
        wait_for(lambda: other.types() == ["client.updated"], "the client at the second")
        assert other.requests[0]["path"] == "/people"
    finally:
        other.stop()


def test_check_logs_in_and_posts_a_test_event(scene):
    scene.start("--check", wait=False)
    assert scene.process.wait(60) == 0, scene.output()
    assert scene.receiver.types() == ["adapter.test"]
    assert "check passed" in scene.output()
    assert not (scene.directory / "state").exists(), "a check keeps no state"

    scene.receiver.respond = lambda event: 500
    scene.start("--check", wait=False)
    assert scene.process.wait(60) == 1
    assert "check failed" in scene.output()


def test_refuses_a_configuration_it_does_not_understand(scene):
    def refused(change, message):
        text = change(scene.config())
        (scene.directory / "adapter.toml").write_text(text, encoding="utf-8")
        result = subprocess.run(OPTIONS.launcher + [OPTIONS.adapter, "--config",
                                                    str(scene.directory / "adapter.toml")],
                                capture_output=True, text=True, timeout=60)
        assert result.returncode == 78, f"{result.returncode}: {result.stderr}"
        assert message in result.stderr, result.stderr

    refused(lambda text: text.replace("ping-interval-seconds", "ping-interval"), "server.ping-interval is not a setting")
    refused(lambda text: text.replace("[events.trades]", "[events.payments]"), "events.payments is not an event type")
    refused(lambda text: text.replace(SECRET, "hunter2"), "webhook.secret must be")
    refused(lambda text: text.replace('password = "secret"', ""), "server.password is required")
    refused(lambda text: text.replace("ws://", "ftp://"), "server.url")
    refused(lambda text: text + "\n[unknown]\n", "unknown is not a setting")
    refused(lambda text: text.replace("login = 100", "login = "), "line ")


def test_two_adapters_do_not_share_a_state_directory(scene):
    scene.start()
    second = subprocess.run(OPTIONS.launcher + [OPTIONS.adapter, "--config", str(scene.directory / "adapter.toml")],
                            capture_output=True, text=True, timeout=60)
    assert second.returncode == 1
    assert "in use by another" in second.stderr


def test_stops_cleanly(scene):
    if OPTIONS.launcher:
        return "skipped: no signal reaches a program under a launcher"
    scene.start()
    assert scene.stop() == 0
    assert "stopped" in scene.output()


# Runs ahead of the test that may put the authority into the system's store.
def test_tls_refuses_a_certificate_nobody_vouches_for(scene):
    if scene.tls.trusted:
        return "skipped: the authority is in the root store"
    scene.start(wait=False)
    wait_for(lambda: "cannot connect" in scene.output(), "the refusal", 30)
    assert not scene.server.called("login"), "nothing is said to a server that is not verified"


def test_tls_with_a_verified_certificate(scene):
    if not OPTIONS.adapter.lower().endswith(".exe"):
        scene.server_settings["ca-file"] = str(scene.tls.ca)
        scene.webhook["ca-file"] = str(scene.tls.ca)
    elif OPTIONS.trust_ca:
        scene.tls.trust()
    else:
        return "skipped: a Windows build trusts the system's store, which needs --trust-ca"
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the trade over TLS")


def test_tls_without_verification_when_told_so(scene):
    scene.server_settings["tls-verify"] = False
    scene.webhook["tls-verify"] = False
    scene.start()
    scene.server.put_trade(sample_trade(1))
    wait_for(lambda: len(scene.receiver.delivered()) == 1, "the trade over TLS")


def main():
    global OPTIONS
    parser = argparse.ArgumentParser(description="The adapter's tests.")
    parser.add_argument("--adapter", required=True, help="the built program")
    parser.add_argument("--launcher", default="", help="a command to run the program with, such as wine")
    parser.add_argument("-k", default="", help="run only the tests whose name contains this")
    parser.add_argument("--trust-ca", action="store_true",
                        help="Windows: put the tests' throwaway authority into the root store for one test")
    OPTIONS = parser.parse_args()
    OPTIONS.adapter = str(Path(OPTIONS.adapter).resolve())
    OPTIONS.launcher = OPTIONS.launcher.split()

    tests = [(name, test) for name, test in globals().items() if name.startswith("test_") and OPTIONS.k in name]
    tls = None
    if any("tls" in name for name, _ in tests):
        if shutil.which("openssl"):
            tls = Tls()
        else:
            print("no openssl command: the TLS tests are skipped")
            tests = [(name, test) for name, test in tests if "tls" not in name]

    failed = []
    for name, test in tests:
        scene = Scene(tls=tls if "tls" in name else None)
        started = time.monotonic()
        try:
            note = test(scene)
            print(f"ok    {name} ({time.monotonic() - started:.2f} s){' — ' + note if note else ''}", flush=True)
        except Exception:  # a failed assertion, a timeout, anything
            failed.append(name)
            print(f"FAIL  {name}\n{traceback.format_exc()}\n--- the adapter's output ---\n{scene.output()}", flush=True)
        finally:
            scene.close()
    if tls:
        tls.close()
    print(f"\n{len(tests) - len(failed)} of {len(tests)} passed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
