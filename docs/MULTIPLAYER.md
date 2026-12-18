# Multiplayer: local wireless (LAN / VPN) and online

*Let's Go*'s **Communicate → Play with others → Nearby player** (Link Trade, Single Battle, Double Battle) uses the
Switch's local wireless (`nn::ldn`) and then plain UDP sockets (`bsd:u`). Both run on the network here.

## For players

- Nothing to set up. Start the game on both computers, choose *Nearby player*, the same link code, done.
- Same LAN: the games find each other by broadcast within a few seconds.
- VPN (WireGuard, wg-easy...): broadcasts don't pass, so each game also sends one small packet to every address of
  each private network it is on, if that network is a /24 or smaller (10.8.0.0/24 → 254 packets every 5 s while
  *Play with others* is open, every 30 s otherwise). One side reaching the other is enough.
- Anything else (a bigger VPN, a /32 address such as Tailscale's, a friend over the internet with a forwarded port):
  **F12 → Multiplayer → Connect by IP address**. That address is then always asked as well (saved as `lan_peers` in
  `larecomp.ini`). The tab also lists the games found and this computer's addresses.
- **IPv6**: a typed IPv6 address (`fd00::2`, `[2001:db8::5]`, link-local with its zone `fe80::1%eth0`) works too;
  the game then also listens on IPv6 (UDP 11453 and the game's port). The search itself stays IPv4 only: only typed
  addresses use IPv6 (a typed host name: IPv4 when it has one). One side typing it is enough, the other answers.
- Firewall: UDP **11453** (discovery and the session) and the game's own UDP port (**12345**) must be allowed in.
  Windows asks once on the first start ("allow access?").

## Online (Faraway player)

- Works out of the box: *Play with others → Faraway player*, the same mode and link code on both sides. To play only
  locally, turn off **Find players online** in the launcher or under **F12 → Multiplayer** (with a notice on what is
  shared).
- **IPv6 is required** on both sides (a public IPv6 address; behind a router's IPv6 firewall is fine, the games punch
  through it). Without IPv6: play as *Nearby player* over a VPN (above).
- Nintendo's game servers are rebuilt inside the port (no Nintendo account, nothing else to run). Players find each
  other through public WebTorrent trackers (`online_trackers` in `larecomp.ini`, default
  `wss://tracker.webtorrent.dev`, `wss://tracker.openwebtorrent.com`, `wss://tracker.novage.com.ua`); each one learns
  its public address from STUN (`online_stun`, default Google and Cloudflare). The game data then goes directly
  between the two computers over UDP (11453 and the game's port), no relay.
- What is shared: the trackers and the other player see your public IPv6 address and a random id; nothing else.
  Messages within a session are only taken from the other player of that session (a session token), so a stranger who
  knows the address can't end or redirect it.
- Local play is unaffected: with online off (or no internet) *Nearby player* works as before.

## How it works

| Part | File |
|---|---|
| Discovery, the session, `ldn:u` | `runtime/services/ldn.c` |
| `bsd:u` on the host's sockets, address mapping | `runtime/services/bsd.c` |
| API between them and the menu | `runtime/lan.h`, `runtime/net_compat.h` (Linux / Winsock) |
| F12 Multiplayer tab | `runtime/ui/menu.mm` (`page_multiplayer`) |

**Discovery** (UDP 11453, own little protocol, magic `LGLN`): every game sends a `HELLO` (name, state) every 2 s to
each subnet's broadcast address, 255.255.255.255, the peers it knows and the typed addresses; plus the sweep (a separate
socket: packets to absent addresses wait for ARP and would block the control socket's send buffer for ~3 s). A swept
`HELLO` asks for an answer, so the other side learns this game too. The packet header carries the sender's control
port, so answers go there.

**Session**: a host (`CreateNetwork[Private]`) answers `PROBE` with `OFFER` (its `NetworkInfo`). `Scan` sends `PROBE`s
the same ways and returns the offers of the last 2.5 s (filtered like the console's ScanFilter). `Connect` /
`ConnectPrivate` sends `JOIN` (session id, node info, passphrase) until `ACCEPT`; the host then sends `NETINFO` (the
network plus each node's real address) every second and on changes, the stations send `ALIVE`. 6 s of silence or a
`LEAVE` ends it (disconnect reason SignalLost / DestroyedByUser).

**What the game does** (Pia, seen in the logs): both players `CreateNetworkPrivate` with the same security parameter
(from the link code) and `ScanPrivate` *while hosting*; once one sees the other, it destroys its network, opens a
station and `Connect`s. When both decide that at the same moment (two copies of one save), both connects fail and the
game retries on its own a few seconds later.

**IPv6**: every real address is kept as IPv6 (IPv4 as `::ffff:a.b.c.d`, `LanAddr` in `runtime/lan.h`). Discovery
has a second socket, IPv6 only, on the same port, used for typed IPv6 addresses alone; the game's sockets are
dual-stack (IPv6 sockets taking IPv4 too; plain IPv4 when the computer has no IPv6). Protocol version 2 (the real
addresses in `NETINFO` are 16 bytes).

**Addresses**: the game sees 169.254.S.(node+1)/24 (S random per network). `bsd.c` maps a node's address to its real
one, the network's broadcast (and 255.255.255.255 while in a network) to every other node, its own to 127.0.0.1, and
real source addresses back to the nodes'. `bind` to a 169.254 address binds to any. So both players' real subnets may
differ (VPN), as long as UDP gets through.

**Sockets** only open while the game is in local wireless (`ldn:u` initialized); elsewhere (Mystery Gift, internet)
`Socket` fails with ENETDOWN as before. `LARECOMP_LAN_SOCKETS=1` / `0` forces it, `LARECOMP_LAN_OFF=1` turns discovery
off, `LARECOMP_BSD_TRACE=1` logs every socket call.

## Testing two games on one computer

Two network namespaces on a bridge (each game its own address, its own data folder):

```sh
sudo ip link add lgbr0 type bridge && sudo ip addr add 10.77.0.1/24 dev lgbr0 && sudo ip link set lgbr0 up
for n in 1 2; do
  sudo ip netns add lg$n
  sudo ip link add veth-lg$n type veth peer name eth0 netns lg$n
  sudo ip link set veth-lg$n master lgbr0 up
  sudo ip -n lg$n addr add 10.77.0.1$n/24 dev eth0; sudo ip -n lg$n link set eth0 up; sudo ip -n lg$n link set lo up
done
# a data folder per game: extracted/ (symlink), cache/, save-pikachu/, larecomp.ini
sudo ip netns exec lg1 runuser -u $USER -- env WAYLAND_DISPLAY=$WAYLAND_DISPLAY XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR \
  LARECOMP_DATA_ROOT=/tmp/lg1 LARECOMP_CTL=/tmp/lg1/ctl build/lasrecomp --play
```

- VPN without broadcasts: in each namespace `nft` drop of `ip daddr { 10.77.0.255, 255.255.255.255 }`.
- Typed address only: `/32` addresses plus `ip route add 10.77.0.0/24 dev eth0`.
- IPv6 only: no IPv4 address, `ip addr add fd77::1$n/64 dev eth0 nodad`, type `fd77::12` in one game.
- `LARECOMP_CTL=<file>` drives a game from outside: write lines to the file, e.g. `A 6`, `WAIT 60`, `DOWN 6`
  (button, frames), `key F12`, `pad rshoulder` / `pad east` (real controller presses: menus), `type 10.77.0.12`.
- Stop test games with `kill -9`: the normal shutdown path crashes in the renderer (`signal 11` after
  `window closed`) and leaves a core dump and a desktop crash notice. That is a separate, older problem.
