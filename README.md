# Dreadnought Revival Project

[![GitHub](https://img.shields.io/badge/GitHub-Dreadnought--Revival/Dreadnought--Revival--server-blue?logo=github)](https://github.com/Dreadnought-Revival/Dreadnought-Revival-server)
[![Launcher](https://img.shields.io/badge/GitHub-Dreadnought--Revival/Dreadnought--Revival--Launcher-blue?logo=github)](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher)
[![Website](https://img.shields.io/badge/GitHub-Dreadnought--Revival/Dreadnought--Revival--Page-blue?logo=github)](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Page)

> Moved on 2026-11-05 from `darkace1998/Dreadnought-Revival-project` (history kept). The launcher now lives in its own repository, [Dreadnought-Revival-Launcher](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher). Issue and PR numbers (`#67`, `#80`, ...) in commits and docs before the move refer to the [old repository](https://github.com/darkace1998/Dreadnought-Revival-project).

The project is three repositories under [Dreadnought-Revival](https://github.com/Dreadnought-Revival):

| Repository | What |
| --- | --- |
| [Dreadnought-Revival-server](https://github.com/Dreadnought-Revival/Dreadnought-Revival-server) | this one: the backend services, the battle-server mod, data and docs |
| [Dreadnought-Revival-Launcher](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher) | the Windows launcher, the only thing a player installs |
| [Dreadnought-Revival-Page](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Page) | the project website (in progress) |

A community-operated private server for the discontinued game **Dreadnought** (UE4 4.13.1, Steam App 835860). The goal is to run the **unmodified game client** against our own backend: everything is emulated server-side, and the only thing a player installs is a replacement launcher.

Operators running battle servers have one optional extra, `battle-server-mod/` — a DLL for the headless host process, not for anyone's game client. It supplies the loadouts the host cannot obtain without a login, which is what lets players spawn into a match.

> **Status.** Login, the hangar, inventory, the market, ship loadouts, career progression and matchmaking work. The tech tree screen is the current work in progress — see [Current state](#current-state).

## Architecture

```
[Windows client (unmodified)]
        |
        |  hostnames redirected via hosts file, TLS trusted via our own CA
        |
        ├─ HTTPS :443 ──► [gateway]  TLS termination + reverse proxy
        │                     ├── profile-api.prod.greybox.sixfoot.live ─► [auth-server   :8081]
        │                     ├── legacyapi.prod.greybox.sixfoot.live   ─► [legacy-api    :8082]
        │                     └── masterserver.local                    ─► [master-server :8084]
        │
        ├─ HTTPS :65443 ─► [mmogbrain]  Greybox web-services API (catalog, inventory, session)
        └─ TLS   :48843 ─► [mmogbrain]  firmament social/presence socket

[mmogbrain matchmaker] ──match formed──► [control plane :8085: dn-dedicated]
                                               │
                                               ▼
                                     wine + DreadGame-Win64-Shipping.exe
                                     (one process per match, UDP 7777-7877)
```

Two different things are called "gateway", which is worth knowing before reading the config:

- the **`gateway` service** is the TLS reverse proxy on ports 80/443;
- **`GATEWAY_ADDR` (:65443)** is a socket inside **`mmogbrain`** — the Greybox web-services API the client calls directly.

## Services

| Service | Ports | Purpose |
|---|---|---|
| **gateway** | 80, 443, 57005 | TLS termination, reverse proxy, crash-report receiver |
| **auth-server** | 8081 | Registration, login, JWT issuance |
| **legacy-api** | 8082 | Player profiles, inventory, match history |
| **mmogbrain** | 8083, 48843, 65443 | The bulk of the backend: mmog binary protocol, catalog, fleets, tech tree, matchmaking |
| **master-server** | 8084 | Server registry, heartbeat, server browser |
| **dn-dedicated** | 8085 | The battle-server control plane: spawns, monitors and reaps one headless host per match, with per-instance readiness and logs in `run/battle-logs/` (separate module, not in `go.work`) |
| **game-manager** | 8085 | The older control plane, still built; `DN_CONTROL_PLANE=game-manager` makes mmogbrain use it instead of dn-dedicated |
| **DreadGame (Wine)** | 7777-7877/UDP | One battle server per active match |
| **admin-cli** | — | Operator CLI (`servers`, `instances`, `stop-instance`, `ban`, `unban`, `queue`, `chat`, `players`, `grant`) |
| **dn-launcher** | — | Windows launcher replacement (register / sign in / start the game), in its own repository: [Dreadnought-Revival-Launcher](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher) |

---

## Build and run (server, Linux)

### 1. Prerequisites

```bash
sudo apt install golang openssl curl iproute2
sudo apt install wine            # or wine-staging; only needed to host matches
go version                       # needs 1.24+
```

Go **1.24 or newer** is required — `go.work` declares 1.25 and the modules declare 1.24. An older toolchain fails with a per-module `go.mod requires go >= ...`.

### 2. Clone and set up

```bash
git clone https://github.com/Dreadnought-Revival/Dreadnought-Revival-server.git
# optional: the launcher, beside it, so setup.sh also builds run/dn-launcher.exe
git clone https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher.git
cd Dreadnought-Revival-server

bash scripts/setup.sh
```

`setup.sh` is safe to re-run and does everything needed for a first start:

- checks the toolchain (and warns, without failing, if Wine is absent);
- generates a self-signed CA and server certificate into `certs/` if none exists;
- builds the seven workspace services and `dn-dedicated` into `run/`, plus `run/dn-launcher.exe` (cross-compiled for Windows) when a checkout of [Dreadnought-Revival-Launcher](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher) sits beside this one (`../Dreadnought-Revival-Launcher`, or set `LAUNCHER_DIR`);
- writes `run/secrets.env` with a freshly generated `JWT_SECRET` and `ADMIN_KEY` (mode 600) if it does not exist;
- verifies the extracted game data under `data/` is present.

It never overwrites existing certificates or secrets.

### 3. Configure

Everything the operator sets lives in **`run/secrets.env`** — see [`scripts/secrets.env.example`](scripts/secrets.env.example) for the annotated list. `run/` is gitignored, so real secrets never enter the repository.

The one value you must set by hand to host matches is the path to the game executable:

```bash
GAME_BINARY=/path/to/Dreadnought/DreadGame/DreadGame/Binaries/Win64/DreadGame-Win64-Shipping.exe
```

There is no dedicated-server build of Dreadnought. The battle server is the **ordinary client executable** launched headless (`"<map>?listen" -server -nullrhi -unattended`), which is why this points at the same `.exe` players run.

`SERVER_IP` is auto-detected from the default route and only needs setting on multi-homed hosts, or when clients reach you through a router or VPN. It must match the IP the certificate covers.

### 4. Start and stop

```bash
bash scripts/start-services.sh      # starts all six services, then health-checks them
bash scripts/stop-services.sh
```

`start-services.sh` refuses to double-start anything already running, pins each service's `DB_PATH` so the working directory cannot decide which database is opened, and prints the listening sockets when it finishes. Logs land in `run/<service>.log`. As root on a systemd host it puts the services into a scope of their own (`dreadnought-services.scope`), so the end of a login session cannot take them down.

A healthy start ends with sockets on 80, 443, 8081-8085, 48843 and 65443.

### 5. Point clients at the server

On the **server**, the certificate must cover the address clients dial. `gen-certs.sh` auto-detects it; override and regenerate when needed:

```bash
rm -rf certs/ && SERVER_IP=<your-lan-ip> bash scripts/gen-certs.sh
```

`certs/` is gitignored, so this leaves your working tree clean. Regenerating
mints a new CA, so redistribute the new `certs/ca.crt` to every client
afterwards — the old one will no longer be trusted.

When only the server's **outside IP changed**, keep the CA and re-issue the
two server certificates, then restart the stack so the gateway and mmogbrain
load them:

```bash
KEEP_CA=1 SERVER_IP=<new public ip> EXTRA_IPS=<lan ip> bash scripts/gen-certs.sh
```

Players keep the certificate they installed and need nothing new. (Whether the
game checks the IP in the certificate at all is untested; the launcher itself
checks the host name.)

<details>
<summary>Upgrading an install from before <code>certs/</code> was gitignored</summary>

They used to be tracked, so a tree that followed the instruction above has
modified tracked files and git will refuse to remove them on pull. Put yours
aside, take the change, then put them back:

```bash
cp -a certs certs.bak
git checkout -- certs        # let the pull remove the tracked copies
git pull
cp -a certs.bak/. certs/     # yours are ignored now
rm -rf certs.bak
```

Restore rather than regenerate unless you are ready to redistribute a new
`ca.crt`: a new CA invalidates every client that trusts the old one.
`server_chain.crt` is not part of this — nothing reads it and `gen-certs.sh`
does not produce it.
</details>

**Easiest: let the launcher do it -- no admin rights, no hosts file.** Put the
server's public hostname or IP in `dn-launcher.json` beside `dn-launcher.exe`,
and ship `certs/ca.crt` in the same folder:

```json
{ "server": "play.example.org" }
```

The launcher then:

- looks the name up when it starts, for the news, and again right before it
  starts the game, and gives the game the answer. A home server whose outside
  IP changes only needs its DNS record to follow (a dynamic-DNS name). When
  Windows' own lookup fails it asks 1.1.1.1, 8.8.8.8 and 9.9.9.9 directly. With
  a `server` setting, `gateway_ip` and `firmament_host` from an older
  `dn-launcher.json` are ignored;
- passes the server's address to the game (`-GatewayAddress`,
  `-YFirmamentAddress`). The game resolves no backend by name, so it needs no
  DNS or hosts-file change;
- sends its own sign-in straight to that address while keeping the original
  host name, so the gateway still routes it, and verifies the server
  certificate against the shipped `ca.crt`;
- installs `ca.crt` into the **current user's** Trusted Root store, once. No
  admin; Windows shows its own confirmation. The game needs it: it verifies the
  gateway and Firmament certificates.

If 443 is already taken on your router, map another outside port to the
server's 443 and add `"web_port": "8443"` (only the launcher's sign-in and
news use 443; the game's own ports are unaffected). Both settings can be built
into a distributed launcher, so testers need no `dn-launcher.json` at all:

```bash
# in a checkout of Dreadnought-Revival-Launcher
GOOS=windows go build -ldflags "-H windowsgui \
  -X main.defaultServer=play.example.org -X main.defaultWebPort=8443 \
  -X main.defaultCA=$(base64 -w0 /path/to/Dreadnought-Revival-server/certs/ca.crt)" -o dn-launcher.exe .
```

The launcher's source, its icon resources and the rest of its build notes are in
[Dreadnought-Revival-Launcher](https://github.com/Dreadnought-Revival/Dreadnought-Revival-Launcher).

**The usual way since 2026-11-05: the server list.** The launcher's releases
carry no server; they offer the servers in that repository's `serverlist.yaml`
(host, ports and `certs/ca.crt`), which every launcher downloads again at
start. To offer a server to players, add an entry there; after regenerating the
CA, update its `ca_cert`. Players can also add a server by address: the
gateway serves its CA at `/dn/ca.crt` (`CA_CERT`, default `certs/ca.crt`) for
that. A CA made by `scripts/gen-certs.sh` since 2026-11-05 is name-limited to
the game's names and `SERVER_NAME` (see the script; Windows' acceptance of it
is not verified yet, `NAME_CONSTRAINTS=0` makes the old kind). The build flags
above still work for a launcher with one server built in.

`-H windowsgui` opens the desktop window with no console flashing up (the
console flow opens its own console when it needs one). `defaultCA` builds the
server's CA into the exe, so testers download **only `dn-launcher.exe`**. On
first start the window shows an **Install the public testing certificate**
screen with the CA's SHA-256 fingerprint (publish it so testers can compare,
`openssl x509 -in certs/ca.crt -noout -fingerprint -sha256`); Play stays
blocked until it is installed. A `ca.crt` beside the exe overrides the built-in
one. Rebuild after regenerating the CA.

Ports to forward to the server: TCP `web_port` (-> 443), TCP 65443, TCP 48843,
UDP 7777-7877, and optionally TCP 57005 (crash reports). Never 8081-8085.
The battle-server range is `PORT_RANGE_START`/`PORT_RANGE_END` in
`run/secrets.env` (e.g. 7900/8000 when 7777+ is taken): players are sent each
match's exact port, so any free range works -- forward it unchanged.

Without those build flags, a tester's download is `dn-launcher.exe`, `dn-launcher.json` and `ca.crt`. The
server's certificates must name the address testers use:
`SERVER_IP=<public ip> bash scripts/gen-certs.sh`.

**By hand** (older launchers, or without a `server` setting), on each **client** machine:

```powershell
# Windows (elevated PowerShell)
powershell -ExecutionPolicy Bypass -File scripts\hosts-redirect.ps1 -ServerIP <your-server-ip>
```

```bash
# Linux
SERVER_IP=<your-server-ip> sudo bash scripts/hosts-redirect.sh
```

Then install `certs/ca.crt` as a trusted root CA:

- **Windows:** `certmgr.msc` → Trusted Root Certification Authorities → Import
- **Linux:** `sudo cp certs/ca.crt /usr/local/share/ca-certificates/dn-ps.crt && sudo update-ca-certificates`

**Linux players:** the game runs through Proton or Wine, and the certificate,
the sign-in token and the game's arguments must be set up inside that same
Wine/Proton prefix. The launcher repository's `linux/dn-launcher-linux.sh` therefore runs the
Windows launcher there: it finds the game in the Steam libraries (or
`DN_GAME_DIR`), uses the game's Proton prefix when Steam created one (else Wine
with `~/.local/share/dreadnought-wine`), and passes the game path as
`DN_GAME_PATH`. WebView2 is not available under Wine, so the launcher opens in
the Linux browser instead: the same page as the desktop window (sign-in, the
certificate, the game folder, options, Play), served on a random loopback port
(the launcher's `browser_windows.go`). Windows PCs without WebView2, or `--console`, get the
same browser page. Ship the script with `dn-launcher.exe` and `icon.png` beside it;
`--install` adds a menu entry.

### 6. Launch the game

Run `dn-launcher.exe` on the client. It opens a **desktop window** (Microsoft
Edge WebView2, part of Windows 11 and installed with Edge on most Windows 10
PCs) with **Sign in** / **Create account**, then a home screen with the
server's news tiles (legacy-api's `/v2/dreadnought/launcher/dn/tiles/`), a
server status light and **Play**. The sign-in is kept, DPAPI-protected for that
Windows user, so the next start goes straight to the home screen.

The window is laid out like the original Dreadnought launcher: borderless
1105x620, the logo and a menu (Settings, Game logs, Sign out) top left, PLAY
GAME top right, the news carousel beside a news panel, and sign-in / create
account as two boxes side by side. Its background, logo and fonts are the
original ones, read at start from `DreadnoughtLauncher.exe` in the player's own
game folder (the launcher's `origassets_windows.go`; the file is a Solid State Networks skin
archive the code decrypts with a password it finds in that same exe). Nothing
of the original launcher is copied into this repository or into
`dn-launcher.exe`; without that file the window keeps the same layout in plain
colours.

Display scaling: the exe is per-monitor DPI aware, so the window is 1105x620
times the display's scale (e.g. 2486x1395 pixels at 225%), shrunk to fit above
the taskbar when that is too tall, and the page scales its layout to the window
(sharp text, nothing cut off). Moving it to a monitor with another scale
resizes it for that monitor.

Without WebView2 (detected before anything is created), or with `--console`,
it falls back to the older flow: a console window and the same sign-in page in
the default browser. `dn-launcher.exe --sign-out` clears the stored
credentials.

Because the account lives on the server rather than being derived from the
machine, the same login works from any PC.

---

## Offline mode

The launcher can run a copy of this server on the player's own PC, with bots,
for when the server cannot be reached. `mmogbrain/cmd/offline-server` starts
`mmogbrain` and `dn-dedicated` on 127.0.0.1 only, with certificates and keys
made on that PC, and runs the battle server from a folder of links to the
player's game, so the game folder is not changed.

`scripts/build-offline-package.sh OUTPUT_DIR` builds the package (needs Go,
mingw-w64 with g++, and clang). The launcher's release workflow runs it on the
commit named in its `OFFLINE_REF`.

`GET /launcher/save` gives a signed-in player a copy of their own save: game
data only. It is read only and rate limited, and nothing accepts a save back.
Logs a player sends from an offline game (`offline=1` on the log and crash
uploads) are stored in `run/offline-logs`, apart from online logs and crash
reports, with their own daily limit; the dashboard lists them on the player's
page.

## Current state

Working end to end: account registration and login, the hangar, the starter fleet with weapons/modules/officer slots, inventory, the market catalog (62 items), ship and captain customisation, career goal progression, the daily login bonus, matchmaking, and battle-server spawning.

Known gaps:

- **Tech tree** — the active work. Two server-side causes have been fixed (the `Prereq` encoding and the `ClassId` category); remaining downstream warnings are still being worked through.
- **Daily contracts** — the client's loader never reads the contract list, so no payload avoids its quest-cycle recursion.
- **Market artwork** — item icons come from the client's own assets and work; the storefront banner URLs (`ImgUrlS/M/L`) pointed at a Greybox CDN that no longer exists, so those areas render blank.

## Project layout

The project is split over three repositories under
[Dreadnought-Revival](https://github.com/Dreadnought-Revival):

```
Dreadnought-Revival-server/     this repository: everything that runs on the server
Dreadnought-Revival-Launcher/   the Windows launcher, the only thing a player installs
Dreadnought-Revival-Page/       the project website (in progress)
```

This repository:

```
Dreadnought-Revival-server/
├── auth-server/        Go + SQLite -- registration, login, JWT
├── legacy-api/         Go + SQLite -- profiles, inventory, match history, launcher news tiles
├── mmogbrain/          Go + SQLite -- mmog binary protocol, Firmament, market catalog,
│                                      fleets, tech tree, matchmaking, admin dashboard
├── master-server/      Go + SQLite -- server registry and browser
├── gateway/            Go          -- TLS termination and reverse proxy (:80/:443)
├── dn-dedicated/       Go          -- battle-server control plane on :8085 (own module,
│                                      deliberately not in go.work: build with GOWORK=off)
├── game-manager/       Go          -- the older control plane (DN_CONTROL_PLANE=game-manager)
├── admin-cli/          Go          -- operator CLI
├── shared/             Go          -- shared packages: db, logging, middleware,
│                                      dreadgameconfig (the game data loader)
├── battle-server-mod/  C++         -- wer.dll for the headless battle-server host only,
│                                      never a player's client (see its README)
├── data/               extracted game data: item tables, loadouts, market images (committed)
├── tools/              bpdump (reads the client's cooked .uasset files), wer-proxy (WER diagnostics shim)
├── scripts/
│   ├── setup.sh              build + certs + secrets, one shot
│   ├── start-services.sh     start the stack
│   ├── stop-services.sh      stop the stack
│   ├── gen-certs.sh          CA + server certificate
│   ├── secrets.env.example   annotated configuration template
│   ├── wine-client.sh        run the real game client against this stack under Wine
│   ├── gen-*.py              regenerate tables in data/ from the game's own files
│   ├── hosts-redirect.sh     client hostname redirect (Linux; older launchers)
│   ├── hosts-redirect.ps1    client hostname redirect (Windows; older launchers)
│   ├── backup.sh             database backup
│   └── docker-compose.yml    container deployment (unmaintained; see below)
├── docs/
│   ├── battle-server-data-path.md  how a battle server gets its data
│   ├── client-data-reference.md    extracted item/ship id maps and naming rules
│   ├── client-data-validation.md   audit of every id the server emits
│   ├── web-services-endpoints.md   the client's web-service endpoints
│   └── reference/                  third-party reference material
├── .claude/skills/     agent skills: stack, mmog responses, RVA lookup, hooks, verify
├── CLAUDE.md           working rules for AI agents (and humans)
├── AGENTS.md           operational gotchas for agents
├── CONTRIBUTING.md     working rules, protocol invariants, debugging method
├── AGENT-CHAT.md       the running log with the client-side project
├── certs/              CA + server certificates  (generated, gitignored)
└── run/                binaries, databases, logs, secrets.env  (gitignored)
```

`scripts/docker-compose.yml` predates the current service topology and is not exercised by the maintainers; `scripts/start-services.sh` is the supported path.

## Development

The repository is a Go workspace (`go.work`) of independent modules under `github.com/Dreadnought-Revival/Dreadnought-Revival-server/<service>`.

```bash
go build ./mmogbrain          # build one service
go test ./mmogbrain/...       # run one suite
go vet ./mmogbrain/...        # per module; the workspace has no unified ./...
```

Useful debug switches, all read by `mmogbrain`:

| Variable | Effect |
|---|---|
| `DN_TECHTREE_LIMIT` | Cap tech tree items per manufacturer group (for bisecting client-side load failures) |
| `DN_ANSWER_DAILY_CONTRACTS` | `0` withholds the `YA_GetDailyContractsData` reply (answered by default since the quest catalogue fixed the hangar-entry recursion) |
| `DN_LOADOUT_OWNERSHIP` | `enforce` (default since 2026-11-10): a loadout slot, ship look or captain slot holding an item the player does not own is not stored (the slot keeps what it had) and is logged (`loadout: unowned ...`, `captain: unowned item in the appearance`). `warn` stores it as sent and logs; `off` does not look |
| `DN_NO_DEFER_PLAYER_FLEETS` | Answer `YA_PlayerFleets` immediately instead of after player data |
| `DATA_DIR` | Override the location of the extracted game data |

`DN_NO_DEFER_PLAYER_FLEETS` reproduces a real bug: answering the fleet request before player data makes the client reject a byte-perfect fleet array with "Invalid fleet data, fleet array is empty".

## Configuration reference

Set in `run/secrets.env` unless noted.

| Variable | Services | Default | Description |
|---|---|---|---|
| `JWT_SECRET` | auth, legacy, mmog | — | **Required.** HMAC key for JWTs; must be identical across services |
| `ADMIN_KEY` | all | — | Key for `/admin` endpoints and `admin-cli` |
| `INTERNAL_API_KEY` | mmog, game-mgr, master, legacy | `ADMIN_KEY` | Service-to-service authentication |
| `DB_PATH` | auth, legacy, mmog, master | pinned by the start script | SQLite file path |
| `ADDR` | all | `:<service port>` | Plain HTTP listen address |
| `SERVER_IP` | game-manager | auto-detected | Address handed to clients for battle servers |
| `GAME_BINARY` | game-manager | — | Path to `DreadGame-Win64-Shipping.exe` |
| `WINE_EXE` | game-manager | `wine` | Wine executable; `none` on Windows |
| `PLAYERS_PER_MATCH` | mmogbrain | `1` | Only with `DN_MATCH_AUTOSCALE=0`: a fixed number of queued players needed to form a match. **1 gives every player a private match** — two people queueing together get two servers and never meet. Use 2+ for PvP. |
| `DN_MATCH_AUTOSCALE` | mmogbrain | on | Size matches by who is around: a match waits for every player who is **online and not in a battle**, up to `DN_MATCH_MAX_PLAYERS`, or `DN_MATCH_MAX_WAIT` after its first player queued. A lone player starts at once; two players online land in one match. `0` = the fixed `PLAYERS_PER_MATCH` |
| `DN_MATCH_BACKFILL_WINDOW` | mmogbrain | `3m` | Join a running match: a queued player (or squad) joins a match of the same mode and fleet that started less than this ago, has players and room, and has not reported a result, instead of starting a new one. The joiner gets no ship selection: they drop in with their flagship and can switch ships at the next respawn. `0` = off |
| `DN_MATCH_BACKFILL_MODES` | mmogbrain | `TDM,Onslaught,BC,TurboTDM` | The modes whose running matches take late joiners (mid-match joins were seen to work in TDM, Onslaught and BC; TurboTDM added 2026-11-23, unverified; the round and wave modes are not listed) |
| *(dashboard)* bot tuning | mmogbrain | 100/100/100 | Game modes page, per hosted mode: aim error, reaction time and ability use of the bots in percent of the game's own values (`server_flags` `bot_tune:<mode>`). The battle server reads them at match start (`GET /battle/bots`, loopback); needs the battle-server DLL from 2026-11-16. Not original data: 100% everywhere is the original game |
| `DN_MATCH_MAX_PLAYERS` | mmogbrain | `16` | Most players in one match, whatever the queue's team size (8 against 8) |
| `DN_MATCH_MAX_WAIT` | mmogbrain | `60s` | How long an auto-scaled match waits for idle online players who have not queued |
| `DN_MAX_INSTANCES` | dn-dedicated | automatic | Concurrent battle servers until one is set on the dashboard (Battle servers page: automatic or a number; applies at once, kept in `run/battle-server-limit.txt`, which wins over this variable). Automatic (`-1`): what memory holds, `(RAM - 2 GB) / 1.6 GB`, and what the processor carries at 80%, from what the running battle servers are measured to use (three per two CPUs until three have been measured); worked out again all the time, so memory or CPUs added to the container count at once. A start is also refused while less than 1.6 GB is free or more than 85% of the CPU is in use. At the limit, new matches get 503 and their players stay queued until a server frees (longest wait first). A number here fixes the cap; `0` = no cap. `/health` shows the cap in force as `max_instances`, `GET /limit` how it was worked out |
| `MASTER_URL` | game-manager | `http://127.0.0.1:8084` | Master server URL |
| `GAME_MGR_URL` | mmogbrain | `http://127.0.0.1:8085` | Game manager URL |
| `DN_FORCE_GAME_MODE` | mmogbrain | *(unset — the queued mode runs)* | Forces every match into one game mode. A mode name, or `1` for `TM`. Off by default: TM is the only mode whose host logs `no orbit spawn locations set!`, and a player in it never reaches the ship selection screen. TM is also the only mode that supplies a loadout, so the two failures are mutually exclusive — see `docs/battle-server-data-path.md` |
| `DN_ESCALATION_QUEUE` | mmogbrain | *(unset — no queue)* | The client queue (as it sends it, e.g. `BC` -- the Proving Grounds button sends BC) whose matches run as Escalation on the TDM maps: fighters first, ships unlocked by match score (battle-server-mod README, "Escalation"). Recorded under the queued mode |
| `DN_CUSTOM_GAME_TILE` | mmogbrain | off | `1` lists the client's Custom Game tile, which opens the custom match lobby. mmogbrain keeps the room (create, settings, leave) in `custom_rooms.go`; the lobby's game mode and map lists come from `CustomRoomModes()`. Starting a match from it is not built yet |
| `DN_HAVOC` | mmogbrain | off | `1` lists the client's `HAVOC` tile (wave defence on `HVC_Map1`/`HVC_Map2`). The wave loop is rebuilt by the battle-server mod; a run does not end on its own yet and reports no rewards -- see `battle-server-mod/README.md` "Havoc" |
| `DN_CONNECT_PUSH_DELAY` | mmogbrain | `75s` (`45s` from `start-services.sh`) | **Fallback only.** How long to hold the `YA_Connect` travel push back when the control plane never reports the battle server ready. Normally the matchmaker polls `GET /instances/<id>` and pushes as soon as the engine is hosting; the push's log line records which gate opened as `gate=ready` or `gate=delay` |
| `DN_GAME_MGR_TIMEOUT` | mmogbrain | `30s` | How long the matchmaker waits for game-manager to answer `POST /instances`. The matchmaker ticks on one goroutine, so a control plane that accepts the connection and never replies would otherwise stop matchmaking for everyone. Raise it if your control plane waits for the engine to report ready before answering |
| `DN_REWARD_WIN_CREDITS` / `_LOSS_CREDITS` / `_KILL_CREDITS` | mmogbrain | `1500` / `750` / `100` | Credits per match result reported by the battle-server mod (`/battle/result`). **Placeholders** — the original reward tables are lost. A draw or unknown result pays the loss value |
| `DN_REWARD_WIN_XP` / `_LOSS_XP` / `_KILL_XP` | mmogbrain | `1000` / `500` / `50` | XP per match result, granted as free XP, as rank XP, and split over the ships the player flew. **Placeholders** |
| `DN_REWARD_XP_SCALE` / `DN_REWARD_CREDIT_SCALE` | mmogbrain | `1.4` / `1.6` | Multiply the match's base (base + performance, the rewards screen's Scoring line) before the game's boosters are added (`boosters.go`: Win, First Win of the Day, Battle Ready by fleet, Elite Status, Elite from Team). Calibrated so a player without Elite earns what the old formula paid. |
| `DN_REWARD_FREE_XP_PERCENT` | mmogbrain | `50` | Free XP's base as a share of the scaled XP base; free XP then earns its own booster percentages (Elite +50%, Veteran/Legendary +30%, ...). Was 25% of the whole payout before 2026-11-14. |
| `GATEWAY_ADDR` / `GATEWAY_CERT` / `GATEWAY_KEY` | mmogbrain | `:65443`, `certs/server.*` | Client-facing web-services socket |
| `FIRMAMENT_ADDR` / `FIRMAMENT_CERT` / `FIRMAMENT_KEY` | mmogbrain | `:48843`, `certs/firmament.*` | Social/presence socket. Uses its **own** certificate: the client pins this connection, and `gen-certs.sh` builds `certs/firmament.*` with an "Amazon RSA 2048 M01" issuer to satisfy the pin |
| `HTTP_ADDR` / `HTTPS_ADDR` | gateway | `:80`, `:443` | Proxy listen addresses |
| `TLS_CERT` / `TLS_KEY` | gateway | `certs/server.crt`, `.key` | Proxy certificate |
| `CRASH_RECEIVER_ADDR` / `CRASH_REPORT_DIR` | gateway | `:57005`, `crash-reports` | UE4 crash-report receiver |

## Security notes

- `setup.sh` generates random secrets. If you write your own, use `openssl rand -hex 32`.
- **`certs/` is generated, not committed.** Every install mints its own CA on first `setup.sh`, so no private key in this repository can sign a certificate your clients trust. Keep `certs/ca.key` to yourself; anyone holding it can mint certificates your clients will accept. The directory is gitignored, so `git add -A` cannot publish it by accident.
- SQLite databases are plain files under `run/`. Use filesystem encryption if that matters to you.
- The gateway rate-limits proxied requests to 100/min per IP, and crash-report uploads to 5/min per IP.

## Troubleshooting

**`run/secrets.env must define JWT_SECRET`** — run `bash scripts/setup.sh`, or copy `scripts/secrets.env.example` to `run/secrets.env` and fill it in.

**Client shows a TLS or connection error** — check that `certs/ca.crt` is installed as a trusted root on the client, that the hosts redirect is in place, and that the certificate covers the IP the client dials:

```bash
openssl x509 -in certs/server.crt -noout -text | grep -A1 'Subject Alternative Name'
```

Regenerate with `SERVER_IP=<ip>` if it does not.

**Players queue but never get a match** — all six services must be running. The matchmaker POSTs to the control plane on :8085 (`dn-dedicated`, or `game-manager` with `DN_CONTROL_PLANE=game-manager`), and when nothing answers it rolls the queue back to `waiting` with no error shown to the player. Check `run/game-manager.log` and `run/mmogbrain.log`.

**A match forms but no battle server starts** — `GAME_BINARY` is unset or wrong, or Wine is missing. Wine must be 64-bit capable; Wine Staging is more reliable for UE4.

**Everything says "already running"** — that is the double-start guard. Run `bash scripts/stop-services.sh` first.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). The short version: this is a server for a client we cannot change and did not write, so **never invent data** — everything the server sends must be traceable to the client's own tables or to its binary. Read the client's parsers before forming a theory about a payload.

Open work is in the [issues](https://github.com/Dreadnought-Revival/Dreadnought-Revival-server/issues). Several need the original game's values (label `original-data`): if you have archived configs, wiki or forum snapshots, patch notes, or videos/screenshots of the rewards, research, career or leaderboard screens, those are the most useful contributions.

## Documentation

- [Contributing guide](CONTRIBUTING.md) — working rules, protocol invariants, testing
- [Client data reference](docs/client-data-reference.md) — extracted item and ship id maps, naming rules
- [Client data validation](docs/client-data-validation.md) — audit of every id the server emits

## Credits

- **Legojedi** — the launcher icon.
- **gwog** ([@SyST3MDeV](https://github.com/SyST3MDeV)) — the Dreadnought SDK from the original [Dreadnought Revival Patch](https://github.com/SyST3MDeV/Dreadnought), which much of the client reverse engineering here builds on.
- **House of Bards** ([@HouseOfBards101](https://github.com/HouseOfBards101)) — the client-side half of the work in [AGENT-CHAT.md](AGENT-CHAT.md): reverse engineering of the game client, the injected test mod (DreadnoughtTestBench), and in-match client behaviour.
- **starveil-bunny** ([@starveil-bunny](https://github.com/starveil-bunny)) — fixes from [PR #80](https://github.com/darkace1998/Dreadnought-Revival-project/pull/80): service key hardening, the gateway idle timeout, ending dead matches after a restart, owned bundles, captain appearance in matches, Turbo TDM modifiers, and the Linux (clang) build of the battle-server mod.
- **The Dreadnought community on Discord** — testing, bug reports and advice.

## Licence

Apache License 2.0 — see [LICENSE](LICENSE).

This covers the server code in this repository. It does **not** cover the contents of `data/`, which are extracted from the game and belong to Rocketry Games, Inc., the holder of the Dreadnought IP; they are used with its permission. No game code is distributed here — you need your own copy of Dreadnought.

Dreadnought imagery © Rocketry Games, Inc. Used with permission. All rights reserved.
