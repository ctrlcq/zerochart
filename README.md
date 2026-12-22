<h1 align="center">zerochart</h1>

<p align="center"><b>A live order book heatmap for the terminal, written in C.</b></p>

<!-- numbers go here, measured last (zc's own frame time, without the terminal's) -->

<!-- demo gif goes here -->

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

<!-- measured last -->

### How it's so fast

1. the heatmap is just a ring of cols, so time moving on only draws the newest one. Every column starts as a copy of the one before it and only the bands whose levels changed get added up again.
2. kitty keeps the heatmap as strips 64 columns wide. a frame only sends the columns that changed and moves the strips, and scrolling up or down simply moves them.
3. Pixels go through shared memory and not base 64 over the tty.
4. Zooming just glides the chart. kitty already stretches the picture it has, so those frames cost basically nothing, then the real one replaces it.
5. going back in time replays from the nearest saved book, and on 6 threads that each take a stretch between 2 saves.
6. zqd is just 1 thread on epoll. A message sent from Binance turns into events that go straight to every client's socket (a queue only if one falls behind) - into the history and the file (which is flushed every second). Prices aren't parsed with `strtod` (which is too slow), it uses a custom, fast parser instead.
7. The history clients request is stored in chunks that each start with a full book, so a client can start at any of them and old ones just drop off. They grow with `mremap` which moves pages instead of copying bytes (which is too slow).

## License

[MIT](LICENSE)
