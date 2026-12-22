#!/usr/bin/env python3
"""zqd against a fake Binance that breaks in every way it can. Each fault gets a zqd, a market and
a client of its own, all at once. After it, the client's book has to be the market's again.

usage: make faults, or tests/faults.py [name...]"""
import asyncio, base64, hashlib, json, os, random, resource, signal, socket, ssl, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = f"{HERE}/out/faults"
CERT, KEY = f"{OUT}/cert.pem", f"{OUT}/key.pem"
R, SNAPSHOT, MORE = 5, 1, 2


PORTS = iter(random.sample(range(20000, 30000), 1000))      # below what outgoing connections get


def free_port():
    for p in PORTS:
        with socket.socket() as s:
            if s.connect_ex(("127.0.0.1", p)):              # nobody there
                return p


class Binance:
    """One market. What's wrong with it is in `accept`, `rest` and `ws`: "ok" or a fault."""

    def __init__(self):
        self.port = free_port()
        self.accept = self.rest = self.ws = "ok"
        self.book = ({4500000 - i: 1.0 + i % 7 for i in range(1, 800)}, {4500000 + i: 1.0 + i % 5 for i in range(1, 800)})
        self.u = 1000
        self.paused = False
        self.skip = 0                       # messages to lose
        self.shift = 0                      # ms its clock is ahead
        self.conns = {}                     # writer: queue of messages
        self.accepted, self.asked, self.opened = [], [], []    # when: connections, books, streams
        self.pings = 0
        self.old = None                     # a stale book for REST

    async def start(self):
        self.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.tls.load_cert_chain(CERT, KEY)
        self.server = await asyncio.start_server(self.client, "127.0.0.1", self.port)
        self.task = asyncio.create_task(self.market())

    async def market(self):
        rnd = random.Random(self.port)
        while True:
            await asyncio.sleep(0.1)
            if self.paused:
                continue
            first, side = self.u + 1, ([], [])
            for _ in range(rnd.randint(1, 30)):
                s = rnd.randint(0, 1)
                p = 4500000 + rnd.randint(1, 900) * (1 if s else -1)
                q = 0.0 if rnd.random() < 0.3 else rnd.randint(1, 99999) / 1000
                self.u += 1
                if q:
                    self.book[s][p] = q
                else:
                    self.book[s].pop(p, None)
                side[s].append([f"{p / 100:.8f}", f"{q:.8f}"])
            now = int(time.time() * 1000) + self.shift
            depth = {"e": "depthUpdate", "E": now, "s": "BTCUSDT", "U": first, "u": self.u, "b": side[0], "a": side[1]}
            trade = {"e": "trade", "E": now, "s": "BTCUSDT", "t": self.u, "p": "45000.00000000", "q": "0.10000000", "T": now - 3, "m": True}
            if self.skip:
                self.skip -= 1
                continue
            for q in self.conns.values():
                for name, d in (("depth@100ms", depth), ("trade", trade)):
                    q.put_nowait(json.dumps({"stream": f"btcusdt@{name}", "data": d}, separators=(",", ":")))

    async def client(self, r, w):
        self.accepted.append(time.monotonic())
        try:
            if self.accept == "hang":       # never says anything
                await asyncio.sleep(60)
            if self.accept == "reset":
                return self.reset(w)
            await w.start_tls(self.tls)
            head = (await r.readuntil(b"\r\n\r\n")).decode()
            path = head.split()[1]
            if path.startswith("/stream"):
                await self.stream(r, w, head)
            else:
                await self.answer(w, path)
        except (OSError, asyncio.IncompleteReadError, ssl.SSLError):
            pass
        finally:
            self.conns.pop(w, None)
            w.close()

    @staticmethod
    def reset(w):
        w.get_extra_info("socket").setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        w.transport.abort()

    def levels(self):
        side = lambda b, down: [[f"{p / 100:.8f}", f"{q:.8f}"] for p, q in sorted(b.items(), reverse=down)]
        return json.dumps({"lastUpdateId": self.u, "bids": side(self.book[0], True), "asks": side(self.book[1], False)},
                          separators=(",", ":")).encode()

    async def answer(self, w, path):
        body, status = b"{}", "200 OK"
        if "exchangeInfo" in path:
            body = (b'{"symbols":[{"baseAsset":"BTC","quoteAsset":"USDT","filters":[{"tickSize":"0.01000000"},'
                    b'{"stepSize":"0.00001000"}]}]}')
        elif "depth" in path:
            self.asked.append(time.monotonic())
            body = self.levels()
            if self.rest == "429":
                status, body = "429 Too Many Requests", b'{"code":-1003,"msg":"Too much request weight used"}'
            if self.rest == "garbage":
                body = body[:len(body) // 2].replace(b",", b"}")
            if self.rest == "old" and self.old:
                body, self.old = self.old, None
        sent = body[:len(body) // 2] if self.rest == "hang" and "depth" in path else body
        w.write(f"HTTP/1.1 {status}\r\nContent-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode() + sent)
        await w.drain()
        if len(sent) < len(body):
            await asyncio.sleep(60)

    @staticmethod
    def frame(op, data):
        n = len(data)
        return bytes([0x80 | op]) + (bytes([n]) if n < 126 else struct.pack(">BH", 126, n)) + data

    async def stream(self, r, w, head):
        key = next(l.split(": ")[1] for l in head.split("\r\n") if l.startswith("Sec-WebSocket-Key"))
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        if self.ws == "no upgrade":
            await asyncio.sleep(60)
        w.write(f"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\n\r\n".encode())
        self.opened.append(time.monotonic())
        if self.ws == "closes":
            return await w.drain()
        q = self.conns[w] = asyncio.Queue()
        pongs = asyncio.create_task(self.pongs(r, w))
        try:
            while True:
                m = await q.get()
                if self.ws != "silent":
                    w.write(self.frame(1, m.encode()))
                    await w.drain()
        finally:
            pongs.cancel()

    async def pongs(self, r, w):
        while True:
            h = await r.readexactly(2)
            mask, data = await r.readexactly(4), await r.readexactly(h[1] & 127)
            if h[0] & 15 == 9:
                self.pings += 1
                if self.ws != "silent":
                    w.write(self.frame(10, bytes(c ^ mask[i & 3] for i, c in enumerate(data))))

    def each(self, f):
        for w in list(self.conns):
            f(w)


class Client:
    """Keeps the book zqd sends, and what it saw on the way."""

    def __init__(self, port, history=0):
        self.port, self.history = port, history
        self.book, self.books, self.events = {}, 0, 0       # id: side, price, size
        self.bad, self.seq, self.quiet, self.last = [], None, 0, None

    async def run(self):
        for _ in range(100):
            try:
                r, w = await asyncio.open_connection("127.0.0.1", self.port)
                break
            except OSError:
                await asyncio.sleep(0.05)
        else:
            return self.bad.append("no relay")
        w.write(json.dumps({"op": "sub", "symbols": ["binance:BTCUSDT"], **({"history": self.history} if self.history else {})}).encode() + b"\n")
        try:
            while True:
                kind, _, _, n, seq, _, _ = struct.unpack("<BBHIQqq", await r.readexactly(32))
                now = time.monotonic()
                if self.last:
                    self.quiet = max(self.quiet, now - self.last)
                self.last = now
                p = await r.readexactly(n * 32 if kind in (1, 5) else 0 if kind == 3 else n)
                if kind == 1:
                    if self.seq is not None and seq != self.seq + 1 and self.books:
                        self.bad.append(f"seq {self.seq} -> {seq}")
                    self.seq = seq
                if kind in (1, 5):
                    self.apply(p)
        except (asyncio.IncompleteReadError, OSError):
            self.bad.append("relay gone")

    def apply(self, p):
        for _, price, size, rest in struct.iter_unpack("<qddQ", p):
            i, act, side = rest & (1 << 56) - 1, rest >> 60, rest >> 58 & 3
            self.events += 1
            if act == R:
                self.book.clear()
                self.books += 1
            elif act in (0, 2):
                self.book[i] = (side, round(price * 100), size)
            elif act == 1:
                self.book.pop(i, None)

    def wrong(self, market):
        ours = {(s, p): q for s, p, q in self.book.values()}
        real = {(s, p): q for s in (0, 1) for p, q in market.book[s].items()}
        return len(set(ours.items()) ^ set(real.items()))


class Failed(Exception):
    pass


class Case:
    def __init__(self, name):
        self.name, self.dir = name, f"{OUT}/{name.replace(' ', '-')}"
        self.m, self.port = Binance(), free_port()
        self.notes = []

    async def begin(self, args=(), files=()):
        os.makedirs(self.dir, exist_ok=True)
        for f in os.listdir(self.dir):
            os.unlink(f"{self.dir}/{f}")
        for f in files:
            open(f"{self.dir}/{f}", "w").close()
        await self.m.start()
        env = dict(os.environ, FAKE_PORT=str(self.m.port), SSL_CERT_FILE=CERT)
        self.log = open(f"{self.dir}/log", "w")
        self.p = await asyncio.create_subprocess_exec(f"{HERE}/zqd-fake", "-o", self.dir, "-p", str(self.port), *args, "BTCUSDT",
                                                      env=env, stderr=self.log, restore_signals=False)
        self.c = Client(self.port)
        self.t = asyncio.create_task(self.c.run())
        await self.until(lambda: self.c.books and self.c.events > 1700, 15, "it never started")

    async def until(self, what, secs, why):
        t = time.monotonic()
        while not what():
            if self.p.returncode is not None:
                raise Failed(f"zqd died: {self.p.returncode}")
            if time.monotonic() - t > secs:
                raise Failed(why)
            await asyncio.sleep(0.02)
        return time.monotonic() - t

    async def back(self, secs):
        """A new book, and live after it."""
        books = self.c.books
        took = await self.until(lambda: self.c.books > books, secs, f"not back after {secs} s")
        events = self.c.events
        await self.until(lambda: self.c.events > events + 20, 3, "back, but nothing comes")
        self.notes.append(f"back in {took:.1f} s")

    async def right(self, client=None):
        self.m.paused = True
        await asyncio.sleep(0.5)
        n = (client or self.c).wrong(self.m)
        self.m.paused = False
        if n:
            raise Failed(f"{n} levels wrong")

    async def end(self):
        """A second client that wants all of it, then ctrl+c."""
        late = Client(self.port, 3600)
        t = asyncio.create_task(late.run())
        await self.until(lambda: late.books, 3, "no history")
        await asyncio.sleep(0.3)
        await self.right(late)
        t.cancel()
        await self.quit(2)
        if self.c.bad != ["relay gone"]:
            raise Failed(", ".join(self.c.bad))
        for f in sorted(os.listdir(self.dir)):
            if f.endswith(".zq"):
                r = subprocess.run([f"{HERE}/zqcheck", f"{self.dir}/{f}"], capture_output=True, text=True)
                if r.returncode:
                    raise Failed(f"{f}: {r.stdout[-200:]}")

    async def quit(self, secs):
        t = time.monotonic()
        self.p.send_signal(signal.SIGINT)
        try:
            await asyncio.wait_for(self.p.wait(), secs)
        except TimeoutError:
            raise Failed(f"still running {secs} s after ctrl+c")
        if self.p.returncode:
            raise Failed(f"exit code {self.p.returncode}")
        await asyncio.sleep(0.05)
        return time.monotonic() - t

    def calm(self, times, since, most, what):
        n = sum(t >= since for t in times)
        self.notes.append(f"{n} {what}")
        if n > most:
            raise Failed(f"{n} {what}, that's how you get banned")


# ---- the faults

async def closed(c):
    c.m.each(lambda w: w.close())
    await c.back(5)

async def reset(c):
    for _ in range(3):
        c.m.each(c.m.reset)
        await c.back(8)

async def last_ping(c):
    """It wants a pong and is gone before it gets one: writing twice to that is a SIGPIPE."""
    for _ in range(3):
        c.m.each(lambda w: (w.write(c.m.frame(9, b"1")), c.m.reset(w)))
        await c.back(8)

async def goodbye(c):
    """Binance does this to everyone after 24 hours."""
    c.m.each(lambda w: w.write(c.m.frame(8, b"\x03\xe8")))
    await c.back(5)

async def cut_off(c):
    """Gone in the middle of a message."""
    c.m.each(lambda w: (w.write(c.m.frame(1, b'{"stream":"btcusdt@depth"' + b" " * 5000)[:900]), w.close()))
    await c.back(5)

async def silent(c):
    """The network's gone, but nobody says so."""
    c.m.ws = "silent"
    await asyncio.sleep(1)
    accepted = len(c.m.accepted)
    await c.until(lambda: len(c.m.accepted) > accepted, 15, "still waiting after 15 s")
    c.m.ws = "ok"
    await c.back(25)

async def quiet(c):
    """No data because nothing happens. That's not a reason to reconnect."""
    c.m.paused = True
    t = time.monotonic()
    await asyncio.sleep(16)
    c.m.paused = False
    c.calm(c.m.accepted, t, 0, "reconnects")
    events = c.c.events
    await c.until(lambda: c.c.events > events + 20, 3, "nothing comes")

async def quiet_start(c):
    """Nothing happens from the moment we connect: we still want the book, and what comes after has to fit."""
    c.m.paused = True
    await asyncio.sleep(0.3)
    books, t = c.c.books, time.monotonic()
    c.m.each(lambda w: w.close())
    await c.until(lambda: c.c.books > books, 5, "no book until something changes")
    await asyncio.sleep(0.5)
    if n := c.c.wrong(c.m):
        raise Failed(f"{n} levels wrong")
    c.m.paused = False
    events = c.c.events
    await c.until(lambda: c.c.events > events + 20, 3, "nothing comes")
    await asyncio.sleep(1)
    c.calm(c.m.asked, t, 1, "books asked for")

async def lost(c):
    """One message never arrives."""
    t = time.monotonic()
    c.m.skip = 1
    await c.back(5)
    if any(a > t for a in c.m.opened):
        raise Failed("it only needed a new book, not a new connection")

async def refused(c):
    c.m.server.close()
    c.m.each(c.m.reset)
    await asyncio.sleep(8)
    c.m.server = await asyncio.start_server(c.m.client, "127.0.0.1", c.m.port)
    await c.back(20)

async def swallowed(c):
    """Not even a no when connecting: a full queue makes Linux drop what comes after it."""
    c.m.server.close()
    c.m.each(c.m.reset)
    full = socket.socket()
    full.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    full.bind(("127.0.0.1", c.m.port))
    full.listen(0)
    waiting = [socket.socket() for _ in range(3)]
    for s in waiting:
        s.setblocking(False)
        s.connect_ex(("127.0.0.1", c.m.port))
    await asyncio.sleep(9)
    for s in waiting + [full]:
        s.close()
    c.m.server = await asyncio.start_server(c.m.client, "127.0.0.1", c.m.port)
    await c.back(15)
    if "can't connect" not in open(f"{c.dir}/log").read():
        raise Failed("it was never swallowed")

async def closes(c):
    """Lets us in and throws us out right away, for a while."""
    t = time.monotonic()
    c.m.ws = "closes"
    c.m.each(lambda w: w.close())
    await asyncio.sleep(10)
    c.m.ws = "ok"
    c.calm(c.m.accepted, t, 8, "connections in 10 s")
    await c.back(20)

async def no_answer(c):
    """Connects, then nothing. Clients still have to hear from us."""
    c.m.accept = "hang"
    c.m.each(c.m.reset)
    await asyncio.sleep(12)
    c.m.accept = "ok"
    await c.back(25)

async def no_upgrade(c):
    c.m.ws = "no upgrade"
    c.m.each(c.m.reset)
    await asyncio.sleep(8)
    c.m.ws = "ok"
    await c.back(25)

async def too_many(c):
    """REST says we ask too much."""
    t = time.monotonic()
    c.m.rest = "429"
    c.m.each(lambda w: w.close())
    await asyncio.sleep(12)
    c.m.rest = "ok"
    c.calm(c.m.asked, t, 6, "books asked for in 12 s")
    await c.back(25)

async def half_a_book(c):
    """REST stops in the middle of the book."""
    c.m.rest = "hang"
    c.m.each(lambda w: w.close())
    await asyncio.sleep(8)
    c.m.rest = "ok"
    await c.back(25)

async def garbage(c):
    c.m.rest = "garbage"
    c.m.each(lambda w: w.close())
    await asyncio.sleep(3)
    c.m.rest = "ok"
    await c.back(20)

async def old_book(c):
    """REST is a bit behind the stream. Normal, it just has to ask again."""
    c.m.old, c.m.rest = c.m.levels(), "old"
    await asyncio.sleep(1)
    c.m.each(lambda w: w.close())
    await c.back(6)

async def frozen(c):
    """It's zqd that was away. Everything it missed is still waiting for it."""
    t = time.monotonic()
    c.p.send_signal(signal.SIGSTOP)
    await asyncio.sleep(12)
    c.p.send_signal(signal.SIGCONT)
    await asyncio.sleep(1)
    c.c.quiet = 0
    c.calm(c.m.accepted, t, 0, "reconnects")

async def midnight(c):
    """A new file, one, even though a trade from before midnight comes after it."""
    day = 86400000
    c.m.shift = day - int(time.time() * 1000) % day - 1000
    await asyncio.sleep(3)
    files = [f for f in os.listdir(c.dir) if f.endswith(".zq")]
    if len(files) != 2 or any(f.endswith(".2.zq") for f in files):
        raise Failed(f"files: {files}")

def ago(days):
    return time.strftime("%Y-%m-%d", time.gmtime(time.time() - days * 86400))

OLD = [f"BTCUSDT-{ago(3)}.zq", f"BTCUSDT-{ago(3)}.12.zq", "BTCUSDT-2020-02-29.zq"]
NEXT = [f"BTCUSDT-{ago(2)}.zq", f"BTCUSDT-{ago(2)}.2.zq"]
KEPT = [f"BTCUSDT-{ago(1)}.zq", f"ETHUSDT-{ago(9)}.zq", f"BTCUSDT-{ago(9)}.1.zq", f"BTCUSDT-{ago(9)}.zq.bak",
        f"BTCUSDT-{ago(9)}.100.zq", f"BTCUSDT-{ago(9)}", "BTCUSDT-2020-02-30.zq", "BTCUSDT.zq", "notes.txt"]

async def old_days(c):
    """-k 2 deletes what's older, when it starts and at midnight, and nothing that isn't zqd's."""
    left = lambda: {f for f in os.listdir(c.dir) if f in OLD + NEXT + KEPT}
    await c.until(lambda: left() == set(NEXT + KEPT), 3, "wrong files at the start")
    day = 86400000
    c.m.shift = day - int(time.time() * 1000) % day - 1000
    await c.until(lambda: not left() & set(NEXT), 4, "nothing deleted at midnight")
    await asyncio.sleep(0.3)
    if left() != set(KEPT):
        raise Failed(f"deleted too much: {set(KEPT) - left()}")
    for f in KEPT:
        os.unlink(f"{c.dir}/{f}")

SETUP = {old_days: (["-k", "2"], OLD + NEXT + KEPT)}        # zqd's arguments, files that are there before it

async def full_disk(c):
    """It can't write anymore: clients shouldn't notice. Once it can, it goes on in a new file."""
    resource.prlimit(c.p.pid, resource.RLIMIT_FSIZE, (70000, resource.RLIM_INFINITY))
    log = lambda: open(f"{c.dir}/log").read()
    await c.until(lambda: "not recording" in log(), 15, "it didn't notice")
    resource.prlimit(c.p.pid, resource.RLIMIT_FSIZE, (resource.RLIM_INFINITY, resource.RLIM_INFINITY))
    await c.until(lambda: log().count("recording to") == 3, 12, "it doesn't go on")
    await asyncio.sleep(1.5)
    c.calm(c.m.accepted, time.monotonic() - 20, 3, "connections")

async def ctrl_c(c):
    """In the middle of trying to connect."""
    c.m.accept = "hang"
    c.m.each(c.m.reset)
    await asyncio.sleep(1.5)
    c.notes.append(f"quit in {await c.quit(2):.2f} s")


FAULTS = [closed, reset, last_ping, goodbye, cut_off, silent, quiet, quiet_start, lost, refused, swallowed, closes, no_answer, no_upgrade, too_many,
          half_a_book, garbage, old_book, frozen, midnight, old_days, full_disk, ctrl_c]


async def run(fault):
    c = Case(fault.__name__.replace("_", " "))
    try:
        await c.begin(*SETUP.get(fault, ()))
        await c.right()
        await fault(c)
        if fault is not ctrl_c:
            await c.right()
            if c.c.quiet > 7:
                raise Failed(f"clients heard nothing for {c.c.quiet:.0f} s")
            await c.end()
        result = "ok"
    except Failed as e:
        result = f"FAIL: {e}"
    finally:
        if c.p.returncode is None:
            c.p.kill()
            await c.p.wait()
        c.t.cancel()
        c.m.task.cancel()
    sanitizer = [l for l in open(f"{c.dir}/log") if "ERROR: " in l or "runtime error" in l]
    if sanitizer:
        result = f"FAIL: {sanitizer[0].strip()}"
    print(f"{c.name:<12} {result}{'  (' + ', '.join(c.notes) + ')' if c.notes else ''}", flush=True)
    return result == "ok"


async def main(names):
    faults = [f for f in FAULTS if not names or f.__name__ in names]
    ok = await asyncio.gather(*(run(f) for f in faults))
    print("faults: ok" if all(ok) else f"faults: {ok.count(False)} FAILED")
    return 0 if all(ok) else 1


if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-days", "2",
                    "-keyout", KEY, "-out", CERT, "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                   check=True, stderr=subprocess.DEVNULL)
    sys.exit(asyncio.run(main(sys.argv[1:])))
