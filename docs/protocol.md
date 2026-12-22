# The zero protocol

One event format for everything. The relay sends it, zc and Depth draw it, `.zq` files store it, and zbt backtests on it. So any tool can read anything another tool made, with no converting in between.

This is draft 1, so nothing's frozen until the relay, zc and Depth all speak it.

Everything is little-endian, and timestamps are nanoseconds since the Unix epoch (int64).

## Events (32 bytes)

This is the exact record Depth already keeps in its `compactBuf`, just with two flag bits added.

| Bytes | Field | Type | |
|---|---|---|---|
| 0-7 | `ts` | int64 | exchange time in ns |
| 8-15 | `price` | float64 | NaN when there's no price (`R`) |
| 16-23 | `size` | float64 | |
| 24-30 | `order_id` | uint56 | 0 for trades and resets |
| 31 | `bits` | uint8 | action (bits 7-4), side (3-2), flags (1-0) |

**Actions:** `A` add (0), `C` cancel (1), `M` modify (2), `T` trade (3), `F` fill (4), `R` reset (5). (Same meanings as Databento's MBO.)

**Sides:** `B` bid (0), `A` ask (1), `N` none (2). For a trade it's the aggressor, so `B` means a buyer hit the ask.

**Flags:**
- Bit 1 is `MORE`: more events from the same exchange message are coming. Only draw the book when it's 0, to prevent drawing half an update (and possibly a crossed book). Old data has 0 everywhere (obviously), so it reads exactly like it does today.
- Bit 0 is `SNAPSHOT`: the event is part of a snapshot (after an `R`) and not live flow.

In C it's just:

```c
struct zq_event {
    int64_t ts;
    double  price, size;
    uint8_t id[7];
    uint8_t bits;
};
static_assert(sizeof(struct zq_event) == 32);
```

## L2 feeds

Feeds that only give price levels (Binance and most crypto) get one fake order per level, the same way Depth's `l2Events` does it:
- A new level is an `A`, a size change is an `M`, and a level that's gone is a `C`.
- The order id stays the same for a (side, price) until it's canceled (`C`) or the next `R`. If that price comes back, it's an `A` with a new id.
- Trades are `T` with order id 0. (They don't change the book by themselves, the next level update does.)

## The wire

TCP for C clients and WebSocket (binary messages) for the browser. Same bytes on both (32 byte header, then the payload).

| Bytes | Field | Type | |
|---|---|---|---|
| 0 | `type` | uint8 | see below |
| 1 | `version` | uint8 | 1 |
| 2-3 | `symbol` | uint16 | id for this stream, given by the `SYMBOL` frame |
| 4-7 | `count` | uint32 | events, or payload bytes for `SYMBOL` and `ERROR` |
| 8-15 | `seq` | uint64 | per symbol, goes up by 1 every `EVENTS` frame. A gap means resubscribe |
| 16-23 | `ts_recv` | int64 | when the relay read the exchange's message |
| 24-31 | `ts_send` | int64 | when the relay wrote this frame |

(It's 32 bytes so the events after it stay 8-aligned.)

**Frame types:**
- `1 EVENTS`: `count` events follow.
- `2 SYMBOL`: `count` bytes of JSON follow, a Depth `SymbolInfo` (symbol, exchange, `priceFormat`, `dataLevel` and so on). Sent once per subscription, before any events, and it's what gives the symbol its id.
- `3 HEARTBEAT`: no payload. Sent once a second when there's nothing else, to tell apart a dead connection from a quiet market. Its `ts_recv` is when the relay last heard anything from the exchange, so if that's more than a few seconds before `ts_send`, the relay is fine but the exchange is gone.
- `4 ERROR`: `count` bytes of UTF-8 text.
- `5 HISTORY`: `count` events follow, same as `EVENTS`, but from the past. Only sent if you ask for it (see below).

**From the client:** one line of JSON (TCP) or a text message (WebSocket):

```json
{"op": "sub", "symbols": ["binance:BTCUSDT"]}
{"op": "unsub", "symbols": ["binance:BTCUSDT"]}
```

**After a `sub`** you get the `SYMBOL` frame, then an `R` and the full book with `SNAPSHOT` set, then live events. So a client never needs anything from before it subscribed.

The snapshot (and every `SYMBOL` and `HEARTBEAT`) has the current `seq`, so the first live frame after it is that + 1. That way every client gets the exact same live frames, and the relay only builds each one once.

**History:** add `history` to a `sub` to also get the last that many seconds:

```json
{"op": "sub", "symbols": ["binance:BTCUSDT"], "history": 3600}
```

It works the same way, just starting earlier. After the `SYMBOL` frame you get an `R` and the full book *as it was back then* (with `SNAPSHOT` set), then everything that happened since, all in `HISTORY` frames. By the end your book is the current one, so there's no second snapshot, and the next `EVENTS` frame is live.

- Anything that happens while it's still sending comes as `HISTORY` too.
- The last `HISTORY` frame has the current `seq`, so the first live frame is that + 1 (same as after a snapshot). Ignore `seq` on the ones before it.
- `ts_recv` is 0, because old events say nothing about latency.
- It's however much the relay has. That can be less than you asked for (it hasn't recorded that much yet), or a bit more (it starts at the last full book it saved before that).
- If the relay lost Binance for a while, there's a hole in the past too, and another `R` and snapshot after it, like in a `.zq` file.

The relay listens on port 2617 (z is the 26th letter, q the 17th).

**Measuring latency:** `ts_recv - ts` is the exchange plus the network, `ts_send - ts_recv` is the relay itself, and the client's clock when it reads the frame minus `ts_send` is the trip to the client. That last one only means something on the same machine, or with synced clocks.

## Files (`.zq`)

What the relay records, one file per symbol per UTC day. It loads with one read (or mmap).

| Bytes | Field | Type |
|---|---|---|
| 0-3 | magic | `"ZQ01"` |
| 4-7 | `json_len` | uint32 |
| 8-15 | `count` | uint64, events |
| 16-23 | `first_ts` | int64 |
| 24-31 | `last_ts` | int64 |

Then `json_len` bytes of `SymbolInfo` JSON, padded with zeros to a multiple of 32, then `count` events.

Every file starts with an `R` and a full snapshot, so a day never needs the day before it. Events are in the order the relay got them, so `ts` is mostly ascending, not strictly (see Binance below).

So if a file has `count` 0 but events after the header, it got cut off mid-write (the relay crashed or something), and its events still read fine up to the last whole one.

## Binance to events

- Streams: `<symbol>@depth@100ms` (level diffs) and `<symbol>@trade`.
- Sync the book the way Binance documents it: buffer the diffs, fetch the REST snapshot, drop the diffs up to its `lastUpdateId`, then apply the rest. That gives an `R` and the snapshot as `SNAPSHOT` events.
- Each diff message turns into `A`/`M`/`C` events, all with `MORE` set except the last one.
- If a diff's first update id doesn't follow the last one, a message got lost. Resync (another `R` and snapshot).
- Trades are `T`, with side `A` when the buyer was the maker (so a seller hit the bid), and `B` otherwise.
- `ts` is the exchange's time: for a trade when it traded (`T`, the same as Binance's own candles), for a depth update when Binance sent it (`E`, the only time it has). Binance gives them in ms, so it's times 1,000,000.
- Depth and trades come in on two separate streams, so `ts` is only mostly ascending (a trade can be a few ms older than the depth update before it). Which is annoying, but better than faking the exchange's times.

## What changes where

- **Depth:** keep the two flag bits through `encodeAt` and `getEvent`, and add a zero adapter that hands `EVENTS` payloads straight to `_preProcessed`.
- **zbt:** read `.zq` files and build bars from the events. Later on, a live mode that reads from the relay.
- **The relay:** new, in C. Binance in, frames out, and `.zq` files on disk (later R2).
- **zc:** new, in C. Frames in, a chart in your terminal out.
