<h1 align="center">zerochart</h1>

<p align="center"><b>A ridiculously fast order book heatmap for the terminal, written in C.</b></p>

<table align="center">
  <tr>
    <td align="center"><b>57 ms</b><br><sub>to open, with an hour of history</sub></td>
    <td align="center"><b>68 µs</b><br><sub>key to screen (scroll)</sub></td>
    <td align="center"><b>0.9%</b><br><sub>of a core, following live</sub></td>
    <td align="center"><b>&lt;5 µs</b><br><sub>Binance message to every client</sub></td>
  </tr>
</table>

<p align="center">
  <img src="assets/demo.gif" alt="zc in kitty, live on BTCUSDT: zooming out, panning back a few minutes, contrast up and down, then back to now" width="720">
</p>

## What it is

There are 2 programs:
- **zqd** records Binance's (more coming soon) order book and trades to `.zq` files, which are then served live to anything on the pc (such as zc). It runs as a service so that it's always recording data for you to use. Stands for "zero queue daemon".
- **zc** draws the data recorded by zqd on a chart. It draws a heatmap of where the liquidity sits, trades as bubbles, and best bid/ask lines. Live from zqd or a replay of any recording. Stands for "zero chart".

And what they do:

- every level of the book shows up as heat. Zooming out, levels add up into bands so walls still stand out.
- you can pan and zoom through everything with the keys or the mouse. Going back in time starts from the closest saved book (which is once every 32768 events). (not from the start.)
- zc opens with an hour of history by default. zqd keeps it in memory and reads it back from its recordings after a restart.
- includes a dom ladder next to the price axis. toggled off by default, press `d` to open it.
- change the heatmap contrast level using keys. Used to fade thin levels out and just leave the big resting orders. Or highlight every single level.
- both automatically reconnect by themselves. For example, if Binance drops a message, zqd gets a fresh book.
- shows the chart using pictures through the kitty graphics protocol (shared memory, or base 64 where it can't). Use a good terminal (kitty/ghostty/etc) with a good graphics protocol, otherwise you'll get horrible resolution.
- only level 2 for now - Binance only gives the total size at each price, not the orders behind it, so zqd stores each price as one stand-in order. The format (Depth format) already holds real orders (L3).
- one documented format for files and over the wire: [`docs/protocol.md`](docs/protocol.md). 32-byte events (little-endian, ofc), easy to read from anything.
- most of the architecture/technical designs taken from [Depth](https://github.com/christtrade/depth), my other project. Built with lots of help from claude. Every number is measured ([benchmarks](#performance)).

## Quick start

```sh
git clone https://github.com/ctrlcq/zerochart && cd zerochart # aur coming when they open up new acc registrations..
make && make install PREFIX=~/.local   # zqd needs openssl
systemctl --user daemon-reload
systemctl --user enable --now zqd      # records BTCUSDT from now on

zc # open the chart
```

Run `systemctl --user daemon-reload` again after every `make install`. User services stop when you log out, `loginctl enable-linger` keeps zqd recording.

## Usage

```sh
zc [-h host] [-p port] [symbol]                  # live from zqd (default binance:BTCUSDT on 127.0.0.1)
zc [-a secs] file.zq                             # replay a recording
zc -P out.ppm [-g WxH] [-a secs] [-d ms] file.zq # one frame to a file
```

| Flag | Does |
|---|---|
| `-a 600` | start this many seconds in (default: the start, or the end for `-P`) |
| `-d 100` | time per column in ms |
| `-r 2` | replay speed |

| Key | Does |
|---|---|
| arrows | pan (hold to keep going) |
| `+` `-` | zoom time |
| `[` `]` | zoom price |
| `f` | back to now and fit the price |
| `c` / `C` | more / less contrast |
| `d` | the ladder on/off |
| `space` | pause (replay) |
| `,` `.` | slower / faster (replay) |
| `k` | all of these on screen |
| `q` | quit |

Mouse: drag to pan, scroll to zoom time, ctrl+scroll (or scroll on the price axis) to zoom price.

```sh
zqd [-o dir] [-k days] [-l addr] [-p port] [-H seconds] [-s] [-c seconds] [-t seconds] [symbol]
```

| Flag | Does |
|---|---|
| `-o dir` | where recordings go (default `~/.local/share/zerochart`) |
| `-k 7` | delete recordings older than that many days (default: keep them all) |
| `-l addr` | address to serve on (default `127.0.0.1`, this machine only) |
| `-p 2617` | port (z is the 26th letter, q the 17th) |
| `-H 3600` | seconds of history kept in memory for clients, 0 for none |
| `-s` | spin instead of sleeping: lower latency, one core at 100% |
| `-c 60` | check the book against Binance's every so often |
| `symbol` | a Binance spot symbol (default `BTCUSDT`) |

To give the service flags:

```sh
systemctl --user edit --stdin zqd <<'EOF'
[Service]
ExecStart=
ExecStart=%h/.local/bin/zqd -k 7
EOF
systemctl --user restart zqd
```

The empty `ExecStart=` clears the one from the unit, otherwise systemd sees two.

Recordings are one file per UTC day, `BTCUSDT-2026-12-22.zq`, and `.2`, `.3`... after a restart. zqd never takes the last bit of the disk.

## Performance

zc is measured with [`bench/zcbench.c`](bench/zcbench.c). It runs zc in a pseudo-terminal that answers like kitty but throws the pictures away, so only zc's own work counts, not kitty's. 192x54 cells (1920x1080 px), a recording of BTCUSDT served live by `tests/zqplay`. Key to screen is from the key being written to the end of the first frame it causes. Ryzen 5 7500F, Linux 7.3.

| | key to screen (p50) | p99 | CPU per key |
|---|---:|---:|---:|
| scroll | 68 µs | 0.63 ms | 1.5 ms |
| pan | 0.84 ms | 1.6 ms | 15 ms |
| zoom | 8.5 ms | 12 ms | 75 ms |
| contrast | 8.5 ms | 9.4 ms | 8 ms |

- opens in 57 ms with an hour of history (877k events) from zqd, and uses 0.9% of a core following live.
- zqd measures itself: a message from Binance is sent to every client 4.1–4.7 µs later (p50, under 40 µs p99), over an hour live, on different days.

run it yourself with `make bench` (it uses your biggest recording, or `make bench ZQ=file.zq`).

### How it's so fast

1. the heatmap is just a ring of cols, so time moving on only draws the newest one. Every column starts as a copy of the one before it and only the bands whose levels changed get added up again.
2. kitty keeps the heatmap as strips 64 columns wide. a frame only sends the columns that changed and moves the strips, and scrolling up or down simply moves them.
3. Pixels go through shared memory and not base 64 over the tty.
4. Zooming redraws from the nearest saved books on 6 threads, then glides there. kitty stretches the picture it already has, so the glide's frames cost basically nothing.
5. going back in time replays from the nearest saved book, and on 6 threads that each take a stretch between 2 saves.
6. zqd is just 1 thread on epoll. A message sent from Binance turns into events that go straight to every client's socket (a queue only if one falls behind) - into the history and the file (which is flushed every second). Prices aren't parsed with `strtod` (which is too slow), it uses a custom, fast parser instead.
7. The history clients request is stored in chunks that each start with a full book, so a client can start at any of them and old ones just drop off. They grow with `mremap` which moves pages instead of copying bytes (which is too slow).

## License

[MIT](LICENSE)
