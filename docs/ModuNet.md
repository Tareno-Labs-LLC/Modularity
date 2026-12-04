# ModuNet: live collaboration

ModuNet lets several people work in one project at once, similar to Roblox Team Create.
Each collaborator's editor camera shows up in the others' scene view as the NetworkPlayer
model, with a name tag in their colour and a thought bubble showing the toolbar icon of
the tool they are using.

| Piece | Where |
| --- | --- |
| Wire protocol (shared) | `src/ModuNet/ModuNetProtocol.h` |
| Editor client | `src/ModuNet/ModuNetClient.*`, `src/ModuNet/ModuNetSocket.*` |
| Editor panel, avatars, name tags | `src/EditorWindows/ModuNetWindow.cpp` (Window > ModuNet) |
| Server | `src/ModuNet/Server/` → `ModuNetServer` executable |
| Avatar model | `Resources/ModuNet-Root/NetworkPlayer/` |

All client code is editor-only (`#if !MODULARITY_RUNTIME_ONLY`); the player is unaffected.

## How it works

- **Host-authoritative sessions.** The editor that hosts a session is the source of truth
  for the project. The server only authenticates users and relays traffic between them.
  It stores no project data. When the host leaves, the session ends for everyone.
- **Projects live in Forgejo.** A session is keyed by the project's Forgejo repository
  (`owner/name`, taken from the project's git remote). Hosting or joining a session
  requires **write access** to that repository. Users only see sessions for repositories
  they can push to.
- **Sign-in uses Forgejo accounts.** Each user creates a Forgejo access token with
  `read:user` and `read:repository` scope. The editor sends it to the ModuNet server, which
  checks it against Forgejo. The server never writes the token to disk. The editor stores it in
  `~/.config/Modularity/modunet.ini` (mode 0600) unless "Remember token" is unchecked.
- **Transport is WebSocket** (`wss://net.moduengine.xyz`), because a Cloudflare Tunnel only
  forwards HTTP and WebSocket traffic. On Linux the editor uses libcurl (loaded at runtime;
  needs a libcurl with WebSocket support, which is the default since curl 8.11). On Windows
  it uses WinHTTP.

### Status

| Piece | State |
| --- | --- |
| Sign-in, sessions, presence (avatars, name tags, action bubbles), chat | Done, tested live |
| Scene sync: objects created, deleted, edited and moved live; collaborators' selections outlined in their colour, with a hanging tether to their camera; "<name> is editing this" note in the Inspector | Done, tested live |
| Terrain sculpt and paint sync (dirty-rectangle patches) | Built, in testing |
| File sync: project files changed during a session (`src/EditorWindows/ModuNetFileSync.cpp`) | Built, in testing |
| Reconnect: dropped editors reconnect and rejoin; a dropped host has `kHostGraceSeconds` (45 s) to come back | Built, tested headless |
| Publish on end (project setting): ending a hosted session checks in and pushes everything | Built, in testing |

How each part works is described at the top of its source file. In short:

- **Scenes.** A joiner loads the host's scene, and everyone works in that scene. Each editor
  streams its own changes to the others: whole objects as scene text, gizmo drags as
  transforms, and terrain sculpting as patches of the touched area. Each member creates
  objects from its own ID range, so two people creating objects at once never collide.
  Undo only reverts your own changes (terrain strokes excepted, see below).
- **Files.** Git decides what has changed. When a joiner joins, the host sends every file
  that either side changed since the shared check-in, and the scene follows once the files
  have arrived. If the two clones are on different check-ins, the joiner sees a warning.
  During the session, every changed file is streamed to everyone. Scene files are skipped,
  because scenes sync live.
- **Backups.** Anything local that a join replaces is copied to `.modunet/backups/` first.
  ModuNet adds `.modunet/` to the project's `.gitignore`.

Known limits:

- A model file (`.fbx`, `.obj`, ...) replaced mid-session needs the scene reopened, because
  models are cached by path.
- Undo can revert a collaborator's terrain stroke, since terrain buffers are not patched
  into undo snapshots.
- Two people editing the same object at the same instant: the last edit wins.

### Open work: faster joins (handoff)

Joining a large scene (RECHARGE: 9 MB of scene text, 2,396 objects) has two costs:

1. **Snapshot size.** The host's scene text goes up the host's home connection
   uncompressed. The engine links only zstd's *decompressor* (`zstddec`, CMakeLists.txt,
   "zstd (decompress only)"). The fix is to add the compressor, compress `kSnapshot` /
   `kUpsert` blobs in `ModuNetSceneSync.cpp` (`WriteBlob` / `ReadBlob`), and decompress on
   receipt. Scene text should compress to roughly a tenth of its size.
2. **Baseline hashing.** `RebuildBaselines` serializes every object once at session start
   (and on scene change) to fingerprint it. That takes about half a second on RECHARGE,
   in one frame. Spread it over frames, or hash the object text that `writeSceneText`
   produces for the snapshot instead of serializing each object again.

Constraints: keep the wire format of other ops unchanged, or bump `kProtocolVersion`.
Never pass more than 1 MiB through `Net::Writer::writeString`, because it silently
truncates (use `WriteBlob`).

## Using it in the editor

1. **Window > ModuNet.**
2. Paste your Forgejo token and click **Sign in**. If the server knows its Forgejo address,
   the panel shows an **Open token page** button.
3. **Host session.** The repository field is filled in from the project's git remote. Set
   up the remote under Window > Version Control if it is empty.
4. Others click **Join** on your session in their panel, with their clone of the same
   repository open.

In a session you get a member list (with **Go to**, which moves your camera behind theirs),
chat, and toggles for cameras and name tags.

## Running the server

### Build

```bash
./build.sh --jobs=6        # also builds build/ModuNetServer (Linux)
```

`ModuNetServer` has no engine dependencies and is statically linked by default
(`MODULARITY_MODUNET_SERVER_STATIC=ON`). Disable the target with
`-DMODULARITY_BUILD_MODUNET_SERVER=OFF`.

> **Build it on the machine that runs it.** A static binary carries the build machine's
> C runtime. On CachyOS the `znver4` repositories compile glibc and libstdc++ with AVX-512,
> so a server built there crashes with `SIGILL` on older CPUs (for example the Skylake
> laptop that hosts net.moduengine.xyz). The server only needs a C++14 compiler, so build
> it on the server as shown below.

```
ModuNetServer [--forgejo http://127.0.0.1:3000] [--forgejo-public https://git.example.com]
              [--bind 127.0.0.1] [--port 7420] [--max-message-mb 64]
```

Each flag also has an environment variable: `MODUNET_FORGEJO`, `MODUNET_FORGEJO_PUBLIC`,
`MODUNET_BIND`, `MODUNET_PORT`, `MODUNET_MAX_MESSAGE_MB`.

- `--forgejo`: the address the server uses to reach Forgejo. It must be a plain `http://` URL,
  so Forgejo has to run on the same machine or a private network.
- `--forgejo-public`: the public Forgejo URL. The editor uses it to link users to the token page.
- Health check: `curl https://net.moduengine.xyz/info`

### Deploy on the NixOS server

Send the sources over and build them there. The build is static against NixOS's generic
glibc, so `nix-collect-garbage` cannot remove anything it needs:

```bash
cd ~/Projects/Modularity
tar czf /tmp/modunet-src.tgz src/ModuNet/ModuNetProtocol.h src/ModuNet/Server \
    src/Network/NetworkSerializer.h src/Network/NetworkSerializer.cpp src/Network/NetworkTypes.h
scp /tmp/modunet-src.tgz modserver:/tmp/
ssh -t modserver 'rm -rf /tmp/modunet-src && mkdir /tmp/modunet-src && tar xzf /tmp/modunet-src.tgz -C /tmp/modunet-src \
  && cd /tmp/modunet-src \
  && nix-shell -p gcc glibc.static --run "g++ -std=c++14 -O2 -march=native -mtune=native -Isrc src/ModuNet/Server/*.cpp src/Network/NetworkSerializer.cpp -pthread -static -o ModuNetServer" \
  && sudo install -D -m 755 ModuNetServer /opt/modunet/ModuNetServer && sudo systemctl restart modunet'
```

Repeat this whenever the server code changes. If `kProtocolVersion` changes, update the
server and the editors together, because a mismatched editor is turned away at sign-in.

Add a service to `/etc/nixos/configuration.nix`. Adjust the Forgejo port and public URL to
match your setup:

```nix
systemd.services.modunet = {
  description = "ModuNet collaboration server";
  after = [ "network-online.target" "forgejo.service" ];
  wants = [ "network-online.target" ];
  wantedBy = [ "multi-user.target" ];
  environment = {
    MODUNET_FORGEJO = "http://127.0.0.1:3000";
    MODUNET_FORGEJO_PUBLIC = "https://pak.moduengine.xyz";
  };
  serviceConfig = {
    ExecStart = "/opt/modunet/ModuNetServer";
    DynamicUser = true;
    Restart = "on-failure";
    RestartSec = 3;
    NoNewPrivileges = true;
    ProtectSystem = "strict";
    ProtectHome = true;
    PrivateTmp = true;
  };
};
```

Then route `net.moduengine.xyz` to it through cloudflared. Use whichever matches how your
tunnel is set up:

- **Tunnel managed in the Cloudflare dashboard** (`cloudflared tunnel run --token ...`):
  Zero Trust > Networks > Tunnels > your tunnel > Public Hostname > Add:
  `net.moduengine.xyz` → `HTTP` → `localhost:7420`.
- **Tunnel managed through NixOS** (`services.cloudflared`):

  ```nix
  services.cloudflared.tunnels."<tunnel-id>".ingress."net.moduengine.xyz" = "http://localhost:7420";
  ```

  Then run `cloudflared tunnel route dns <tunnel-name> net.moduengine.xyz` once to create the DNS record.

Apply and check:

```bash
sudo nixos-rebuild switch
systemctl status modunet
journalctl -u modunet -f        # sign-ins, sessions, joins
curl https://net.moduengine.xyz/info
```

No firewall port needs opening. The server listens on 127.0.0.1 only, and cloudflared
connects outward to Cloudflare.
