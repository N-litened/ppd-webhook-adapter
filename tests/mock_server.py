"""A stand-in for a trading server's manager endpoint, for the tests.

It speaks as much of the manager protocol as the adapter uses — `login`,
`resume`, `subscribe`, `ping`, `bootstrap`, `orders-changed`,
`clients-changed`, `accounts-changed`, `clients-all`, `clients-all-users` and
the `delta` notification — over a WebSocket at `/api/manager`, and keeps
trades, clients and accounts a test changes at will.

    python3 tests/mock_server.py --port 8080

serves a few records and changes one every few seconds, to try the adapter
without a trading server: log in as manager 100 with the password `secret`.

Needs the `websockets` package.
"""

import argparse
import asyncio
import json
import secrets
import threading
import time

import websockets


class MockServer:
    def __init__(self, login="100", password="secret", ssl_context=None):
        self.login, self.password, self.ssl_context = login, password, ssl_context
        self.rights = {"see-trades": True, "user-details": True, "admin": False, "accounts-pattern": "*"}
        self.revision = 100
        # collection -> key -> (record, the revision that wrote it)
        self.records = {"trades": {}, "clients": {}, "accounts": {}}
        # collection -> [(key, the revision that deleted it, the record it last held)]
        self.deleted = {"trades": [], "clients": [], "accounts": []}
        # False: a server of an earlier release, with `orders-changed` alone.
        self.feeds = True
        # Whether the manager's accounts pattern selects an account record.
        self.scope = lambda account: True
        self.tokens = set()
        self.calls = []     # (method, params), in the order they arrived
        self.refuse = {}    # method -> (code, domain code, message) to answer with
        self.port = None
        self._connections = {}  # websocket -> the topics it subscribed to
        self._lock = threading.Lock()
        self._loop = None
        self._stopping = None
        self._thread = None

    # -- what a test does to the server -----------------------------------

    def start(self, port=0):
        started = threading.Event()

        async def serve():
            self._loop = asyncio.get_running_loop()
            self._stopping = asyncio.Event()
            async with websockets.serve(self._connection, "127.0.0.1", port, ssl=self.ssl_context,
                                        max_size=None) as server:
                self.port = server.sockets[0].getsockname()[1]
                started.set()
                await self._stopping.wait()

        self._thread = threading.Thread(target=lambda: asyncio.run(serve()), daemon=True)
        self._thread.start()
        if not started.wait(10):
            raise RuntimeError("the mock server did not start")
        return self.port

    def stop(self):
        self._loop.call_soon_threadsafe(self._stopping.set)
        self._thread.join(10)

    def put_trade(self, record, announce=True):
        self._put("trades", record["ticket"], record, announce)

    def remove_trade(self, ticket, announce=True):
        self._put("trades", ticket, None, announce)

    def put_client(self, record, announce=True):
        self._put("clients", record["client"], record, announce)

    def delete_client(self, client, announce=True):
        self._put("clients", client, None, announce)

    def put_account(self, record, announce=True):
        self._put("accounts", record["account"], record, announce)

    def delete_account(self, account, announce=True):
        self._put("accounts", account, None, announce)

    def restore(self, revision):
        """Puts a backup from `revision` in the server's place, holding no record."""
        with self._lock:
            for collection in self.records:
                self.records[collection].clear()
                self.deleted[collection].clear()
            self.revision = revision

    def announce(self, topics):
        """Sends a `delta` naming the topics to every connection subscribed to one."""
        async def send():
            for connection, subscribed in list(self._connections.items()):
                named = [topic for topic in topics if topic in subscribed]
                if named:
                    await self._send(connection, {"jsonrpc": "2.0", "method": "delta",
                                                  "params": {"revision": self.revision, "topics": named}})
        asyncio.run_coroutine_threadsafe(send(), self._loop).result(10)

    def drop_connections(self):
        """Closes every socket, as a restart of the server does."""
        async def close():
            for connection in list(self._connections):
                await connection.close()
        asyncio.run_coroutine_threadsafe(close(), self._loop).result(10)

    def connected(self):
        return len(self._connections)

    def called(self, method):
        with self._lock:
            return [params for name, params in self.calls if name == method]

    # -- the protocol ------------------------------------------------------

    def _put(self, collection, key, record, announce):
        with self._lock:
            self.revision += 1
            if record is None:
                last = self.records[collection].pop(key)[0]
                self.deleted[collection].append((key, self.revision, last))
            else:
                self.records[collection][key] = (dict(record), self.revision)
        if announce:
            self.announce([collection])

    async def _send(self, connection, message):
        try:
            await connection.send(json.dumps(message))
        except websockets.ConnectionClosed:
            pass

    async def _connection(self, connection):
        path = getattr(getattr(connection, "request", None), "path", "/api/manager")
        if path != "/api/manager":
            await connection.close(1008, "no such endpoint")
            return
        session = {"token": None}
        self._connections[connection] = set()
        try:
            async for text in connection:
                message = json.loads(text)
                method, params = message.get("method"), message.get("params", {})
                with self._lock:
                    self.calls.append((method, params))
                try:
                    answer = {"result": self._answer(connection, session, method, params)}
                except Refusal as refusal:
                    answer = {"error": {"code": refusal.code, "message": refusal.message,
                                        "data": {"code": refusal.domain_code, "details": refusal.details}}}
                if "id" in message:
                    await self._send(connection, {"jsonrpc": "2.0", "id": message["id"], **answer})
        except websockets.ConnectionClosed:
            pass
        finally:
            self._connections.pop(connection, None)

    def _session_payload(self, token):
        return {"token": token, "protocol-version": 1, "revision": self.revision,
                "time-ms": int(time.time() * 1000), "session-started-ms": int(time.time() * 1000),
                "principal": {"login": self.login, "manager": {"account": int(self.login), **self.rights}}}

    def _answer(self, connection, session, method, params):
        if method in self.refuse:
            raise Refusal(*self.refuse[method])
        if method == "ping":
            return {"time-ms": int(time.time() * 1000), "revision": self.revision}
        if method == "login":
            if str(params.get("login")) != self.login or params.get("password") != self.password:
                raise Refusal(-32007, "invalid-credentials", "The login or password is wrong")
            session["token"] = secrets.token_urlsafe(24)
            self.tokens.add(session["token"])
            return self._session_payload(session["token"])
        if method == "resume":
            if params.get("token") not in self.tokens:
                raise Refusal(-32000, "invalid-session", "The session is gone")
            session["token"] = params["token"]
            return self._session_payload(session["token"])
        if session["token"] not in self.tokens:
            raise Refusal(-32000, "unauthenticated", "Log in first")
        if method == "bootstrap":
            payload = self._session_payload(session["token"])
            del payload["token"]
            return payload
        if method == "subscribe":
            self._connections[connection] = set(params["topics"])
            return {"revision": self.revision}
        if method == "orders-changed":
            return self._changed("trades", params)
        if method == "clients-changed" and self.feeds:
            return self._changed("clients", params)
        if method == "accounts-changed" and self.feeds:
            return self._changed("accounts", params, self.scope)
        with self._lock:
            clients = {client: record for client, (record, _) in self.records["clients"].items()}
            accounts = [record for record, _ in self.records["accounts"].values() if self.scope(record)]
        if method == "clients-all":
            return [{**record, "account-count": sum(1 for account in accounts if account.get("client") == client)}
                    for client, record in clients.items()]
        if method == "clients-all-users":
            return [{"account-record": record,
                     **({"client-record": clients[record["client"]]} if record.get("client") in clients else {})}
                    for record in accounts]
        raise Refusal(-32601, "", "Method not found")

    def _changed(self, collection, params, seen=lambda record: True):
        """What the server's `-changed` methods answer: the records written
        since a revision, each once, in key order, and the keys deleted."""
        with self._lock:
            since = params.get("since-revision")
            limit = params.get("max-count", 10000)
            after = since or 0
            changes = sorted([(revision, key, False) for key, (_, revision) in self.records[collection].items()
                              if revision > after] +
                             [(revision, key, True) for key, revision, _ in self.deleted[collection]
                              if revision > after and key not in self.records[collection]])
            answer = {"whole": since is None, "revision": max(self.revision, after)}
            if len(changes) > limit:
                # Every record of the change that wrote the last one comes
                # with it, and the answer names that change's revision.
                last = changes[limit - 1][0]
                kept = [change for change in changes if change[0] <= last]
                if len(kept) < len(changes):
                    answer["truncated"] = True
                    answer["revision"] = last
                changes = kept
            last_held = {key: record for key, _, record in self.deleted[collection]}
            answer["records"] = [self.records[collection][key][0] for _, key, gone in sorted(changes, key=lambda c: c[1])
                                 if not gone and seen(self.records[collection][key][0])]
            removed = sorted(key for _, key, gone in changes if gone and seen(last_held[key]))
            if removed:
                answer["removed"] = removed
            return answer


class Refusal(Exception):
    def __init__(self, code, domain_code, message, details=None):
        super().__init__(message)
        self.code, self.domain_code, self.message, self.details = code, domain_code, message, details or {}


def sample_trade(ticket, account=101, **changes):
    record = {"ticket": ticket, "account": account, "open-time-ms": 1797000000000 + ticket,
              "reason": "tr-reason-client", "comment": "", "symbol": "EURUSD", "price-digits": 5,
              "profit-digits": 2, "cmd": "op-buy", "volume-sats": "10000000", "state": "ts-open-normal",
              "open-price": 1.1002, "open-conv-rate": 1.0, "commission-sats": "0", "swaps-sats": "0",
              "profit-sats": "-200000000", "taxes-sats": "0", "margin-rate": 1.0}
    record.update(changes)
    return record


def sample_client(client, **changes):
    record = {"client": client, "name": f"Client {client}", "country": "France", "city": "Paris",
              "region": "", "zip-code": "", "address": "", "lead-source": "", "phone": "",
              "email": f"client{client}@example.invalid", "id-document": "", "status-label": "",
              "reg-date-ms": 1797000000000, "kyc-status": "kyc-none"}
    record.update(changes)
    return record


def sample_account(account, client=None, **changes):
    record = {"account": account, "alias": "", "enable-change-password": True, "group": "demo",
              "enable": True, "enable-read-only": False, "comment": "", "leverage": 100, "color": 0}
    if client is not None:
        record["client"] = client
    record.update(changes)
    return record


def main():
    parser = argparse.ArgumentParser(description="A stand-in for a trading server's manager endpoint.")
    parser.add_argument("--port", type=int, default=8080)
    arguments = parser.parse_args()
    server = MockServer()
    server.put_client(sample_client(101), announce=False)
    server.put_account(sample_account(101, client=101), announce=False)
    server.start(arguments.port)
    print(f"A mock manager endpoint at ws://127.0.0.1:{server.port}/api/manager — login 100, password secret."
          " A trade, an account or a client changes every few seconds; Ctrl+C stops.", flush=True)
    ticket = 1000
    try:
        while True:
            time.sleep(3)
            ticket += 1
            server.put_trade(sample_trade(ticket))
            time.sleep(3)
            server.put_trade(sample_trade(ticket, state="ts-closed-normal", **{
                "close-price": 1.1052, "close-time-ms": int(time.time() * 1000), "profit-sats": "5000000000"}))
            time.sleep(3)
            server.put_account(sample_account(101, client=101, leverage=50 + ticket % 5 * 50))
            server.put_client(sample_client(101, city=["Paris", "Lyon", "Nice"][ticket % 3]))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
