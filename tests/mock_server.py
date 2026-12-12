"""A stand-in for a trading server's manager endpoint, for the tests.

It speaks as much of the manager protocol as the adapter uses — `login`,
`resume`, `subscribe`, `ping`, `bootstrap`, `orders-changed`, `clients-all`,
`clients-all-users` and the `delta` notification — over a WebSocket at
`/api/manager`, and keeps trades, clients and accounts a test changes at will.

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
        self.trades = {}    # ticket -> (record, the revision that wrote it)
        self.removed = []   # (ticket, the revision that removed it)
        self.clients = {}   # client -> record
        self.accounts = {}  # account -> record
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
        with self._lock:
            self.revision += 1
            self.trades[record["ticket"]] = (dict(record), self.revision)
        if announce:
            self.announce(["trades"])

    def remove_trade(self, ticket, announce=True):
        with self._lock:
            self.revision += 1
            del self.trades[ticket]
            self.removed.append((ticket, self.revision))
        if announce:
            self.announce(["trades"])

    def put_client(self, record, announce=True):
        self._put(self.clients, record["client"], record, "clients", announce)

    def delete_client(self, client, announce=True):
        self._put(self.clients, client, None, "clients", announce)

    def put_account(self, record, announce=True):
        self._put(self.accounts, record["account"], record, "accounts", announce)

    def delete_account(self, account, announce=True):
        self._put(self.accounts, account, None, "accounts", announce)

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

    def _put(self, collection, key, record, topic, announce):
        with self._lock:
            self.revision += 1
            if record is None:
                del collection[key]
            else:
                collection[key] = dict(record)
        if announce:
            self.announce([topic])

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
            return self._orders_changed(params)
        if method == "clients-all":
            with self._lock:
                return [{**record, "account-count": sum(1 for account in self.accounts.values()
                                                        if account.get("client") == client)}
                        for client, record in self.clients.items()]
        if method == "clients-all-users":
            with self._lock:
                return [{"account-record": record,
                         **({"client-record": self.clients[record["client"]]}
                            if record.get("client") in self.clients else {})}
                        for record in self.accounts.values()]
        raise Refusal(-32601, "", "Method not found")

    def _orders_changed(self, params):
        with self._lock:
            since = params.get("since-revision")
            limit = params.get("max-count", 10000)
            written = sorted((revision, ticket) for ticket, (_, revision) in self.trades.items()
                             if since is None or revision > since)
            answer = {"whole": since is None, "revision": max(self.revision, since or 0)}
            if len(written) > limit:
                # Every record of the change that wrote the last one comes
                # with it, and the answer names that change's revision.
                last = written[limit - 1][0]
                kept = [entry for entry in written if entry[0] <= last]
                if len(kept) < len(written):
                    answer["truncated"] = True
                    answer["revision"] = last
                written = kept
            answer["records"] = [self.trades[ticket][0] for _, ticket in written]
            if since is not None:
                answer["removed"] = [ticket for ticket, revision in self.removed
                                     if since < revision <= answer["revision"]]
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
