# Hosting matches for the server

Your Linux machine runs battle servers for matches the main server forms. The
main server stays in charge of accounts, matchmaking and rewards; it treats
everything your machine reports as unproven.

## What you need

- Linux x86_64 that you can leave running, kernel 5.16 or newer (fsync).
- A public IPv4 address and a UDP port range you can open.
- Your own copy of the game files, the same version the server uses. They are
  only read; the agent makes its own folder of links with the mod in it.
- `xvfb` and `tar` (`sudo apt install xvfb tar`). Wine is downloaded by the
  agent (a pinned GE-Proton release, checked against its checksum) and used
  only by the agent. If Wine cannot start, the self-test names the missing
  system library.
- From the operator: the server's address and the SHA-256 fingerprint of its
  certificate authority.
- About 2-3 GB of memory and 1-2 processor cores per running match.

The mod DLL and the orders come from the operator, and Wine is not a sandbox:
what runs can read whatever your user can read. Use a separate, unprivileged
account for the agent on a machine you do not keep private data on.

## Firewall

- Incoming: only the UDP port range you choose, e.g. 7800-7819. Forward it on
  your router if the machine is behind one.
- Outgoing: TCP 443 to the main server (TCP 80 once, to fetch its
  certificate), and UDP replies from your port range.
- No incoming TCP port is needed.

## Set up

    install -D -m 755 dn-dedicated ~/.local/bin/dn-dedicated
    ~/.local/bin/dn-dedicated agent setup

Setup asks for the server address, the certificate fingerprint, the game
folder, the port range and a match limit, then for your player account. The
password is typed without echo, sent once to the server's sign-in and not
stored. It prints a short code such as `K7F-29Q`: tell the operator that code,
the dashboard shows the same one. A request expires after 7 days.

Then it checks the machine and runs one test match without players. Repeat it
any time with `dn-dedicated agent doctor` (stop the service first).

To keep it running:

    cp deploy/dn-host.service ~/.config/systemd/user/
    systemctl --user daemon-reload
    systemctl --user enable --now dn-host
    sudo loginctl enable-linger "$USER"
    journalctl --user -u dn-host -f

Until the operator approves your request it gets no matches. A new host starts
on trial: two matches at once at most.

The server pauses your host until the operator confirms it again if your public
address changes or the game files no longer match.

## What the operator sees

- Your player account and its history on the server.
- Your public address, country and provider, the round-trip time and whether
  the UDP ports answer.
- Operating system, kernel, processor, memory, free disk space, agent and Wine
  version.
- The result of comparing your game files (counts and up to ten file names) and
  of the self-test.
- While connected: the number of matches, processor and memory use.

No file contents and nothing else from your machine are sent.

## What your machine learns about players

Players connect directly to your machine, so it sees their addresses, their
names in the game and what they fly. Do not collect, keep or pass that on. You
do not get their account ids: each match uses random ones.

## What is kept on your machine

`~/.local/share/dn-host` (change with `--dir` or `DN_HOST_DIR`): your settings,
the server's certificate, this host's key (`host.key`, readable only by you; it
is what identifies the host, keep it private), the downloaded Wine, its prefix
and the match logs.

## Remove it

    systemctl --user disable --now dn-host
    rm ~/.config/systemd/user/dn-host.service ~/.local/bin/dn-dedicated
    rm -r ~/.local/share/dn-host

Then ask the operator to refuse the host, and close the UDP ports again.

## For the operator

1. Publish what hosts are checked against, and again after every mod or game
   file change: `scripts/make-host-files.sh /path/to/DreadGame`
2. Optionally set `DN_HOSTS_DISCORD_WEBHOOK` and the address tables in
   `run/secrets.env`.
3. Build the program owners get:
   `cd dn-dedicated && GOWORK=off CGO_ENABLED=0 go build .`
4. Give them the server's public address and the CA fingerprint:
   `openssl x509 -in certs/ca.crt -noout -fingerprint -sha256`
5. Approve on the dashboard, page Match hosts.
