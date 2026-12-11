# Ctrl-IRL OBS SRTLA Source

An OBS input source that receives bonded SRTLA streams and outputs decoded
video and audio to OBS. It builds for Linux (x86_64 and arm64), Windows x64,
and macOS Apple silicon (arm64).

## Architecture

Everything runs inside the OBS process; the plugin does not start any external
program.

- **Embedded SRTLA receiver.** The receiver from
  [irlserver/srtla](https://github.com/irlserver/srtla) (pinned revision
  `b8359bc`) is compiled into the plugin as a static library, together with
  header-only spdlog. Its event loop runs on a plugin thread, and its log
  output goes to the OBS log with the prefix `[ctrlirl-obs-srtla-source] srtla:`.
  Upstream targets Linux (BSD sockets, `epoll`, `recvmmsg`); the patch in
  `cmake/patches/srtla-portable-sockets.patch`, applied when the sources are
  fetched, routes its socket calls through `src/compat/srtla_platform.h`,
  which maps to Winsock plus [wepoll](https://github.com/piscisaureus/wepoll)
  on Windows, `epoll` to kqueue on macOS, and to native calls on Linux.
- **libsrt.** On Linux and macOS, Haivision libsrt (release `v1.5.7`) is built
  from source as a static library and linked into the plugin, together with
  static OpenSSL `libcrypto` for SRT encryption support. Linux linker options
  keep these symbols private, so they do not clash with the system libsrt that
  OBS's own FFmpeg may load into the same process. On Windows the plugin links
  against the `srt.dll` that OBS Studio itself ships (from obs-deps); DLLs
  have separate symbol namespaces, so no clash is possible there. libsrt
  messages appear in the OBS log with the prefix `[ctrlirl-obs-srtla-source] libsrt:`.
- **SRT + decode pipeline.** Each source terminates SRT on a libsrt listener
  bound to loopback (`127.0.0.1`) on an ephemeral port, purely inside the
  process — it is not reachable from the network, so SRT itself opens no port
  that has to exist outside OBS or be allowed through a firewall. The one and
  only inbound port is the SRTLA UDP port configured per source. The embedded
  receiver accepts the bonded SRTLA links on that UDP port and forwards the
  reassembled SRT traffic to the loopback listener. FFmpeg reads the SRT
  payload as MPEG-TS, demuxes it, decodes it (e.g. H.264/HEVC with AAC), and
  sends timestamped frames to OBS.
  Decoded video and audio are passed to OBS in their native format whenever
  OBS supports it (8/10-bit YUV 4:2:0, 4:2:2, 4:4:4, NV12, P010, HDR PQ/HLG;
  integer or float audio in mono, stereo, 2.1, 4.0, 4.1, 5.1 or 7.1), so the
  common case needs no conversion. Other pixel formats are converted to I420
  with swscale, and other audio layouts are downmixed to stereo with
  swresample.

At runtime the plugin needs only libraries that OBS itself already provides:
libobs, FFmpeg 5.1 or newer (`libavformat`, `libavcodec`, `libavutil`,
`libswresample` and `libswscale`), the C/C++ runtime and, on Windows, OBS's
`srt.dll`. On Linux and macOS the embedded libsrt is linked against the
system OpenSSL 3 `libcrypto`, which OBS itself pulls in on those platforms.
No system libsrt and no `srtla_rec` are needed.

### Why a loopback SRT listener?

The loopback listener looks like an extra socket, so it is worth explaining
why the data cannot simply be passed in memory:

- SRTLA relays wire-level SRT packets, not MPEG-TS. The SRT handshake, AES
  decryption, retransmissions and reordering all live in that packet layer,
  and only a libsrt endpoint can turn them back into a byte stream. libsrt
  requires real UDP sockets; it has no in-memory transport.
- Skipping the hop would therefore mean forking the embedded srtla receiver
  *and* reimplementing SRT termination on top of it. That loses passphrase
  enforcement, stream ID rejection, `LOSSMAXTTL` handling and the encryption
  statistics the source settings and `GetSrtStats` build on.
- The decode path is already buffer-based: FFmpeg reads from a custom AVIO
  callback, not from a URL, so the loopback socket is the only piece of the
  pipeline that touches a socket API.
- A loopback listener costs essentially nothing: one UDP socket bound to
  `127.0.0.1` on a random port, unreachable from any other machine, with no
  firewall rule and no port to configure. Its copying overhead is negligible
  next to H.264/HEVC decoding.

In short, the network exposure is removed — that is what a loopback bind
achieves — while the socket itself stays because terminating SRT requires it.

## Build

### Linux

On Ubuntu or Pop!\_OS, run the setup script. It installs the compiler, CMake,
Ninja, git and the OBS, FFmpeg and OpenSSL development packages, then builds
the plugin:

```sh
./scripts/deps-and-build.sh
```

The script requires `sudo` for system package installation. On the first
configure, CMake downloads the pinned SRTLA, spdlog and libsrt sources into
`build_x86_64` (`_deps/` and `srt_external-prefix/`), so network access is
needed once. For offline builds of SRTLA and spdlog, pass local checkouts
with `-DFETCHCONTENT_SOURCE_DIR_SRTLA=/path/to/srtla` and
`-DFETCHCONTENT_SOURCE_DIR_SPDLOG=/path/to/spdlog`. libsrt is always fetched
from its git repository at the `SRT_GIT_TAG` release.

To build the plugin again after setup, use:

```sh
./scripts/build.sh
```

The plugin is written to `build_x86_64/ctrlirl-obs-srtla-source.so`. This single
module contains the SRTLA receiver and libsrt; its shared-library dependencies
are the FFmpeg, OpenSSL and C/C++ runtime libraries only. To confirm that no
static libsrt copy leaked into them as a shared dependency:

```sh
readelf -d build_x86_64/ctrlirl-obs-srtla-source.so | grep NEEDED
```

Only `libobs`, the `av*`/`sw*` FFmpeg libraries, `libcrypto.so.3` and the
system C/C++ runtime should be listed — no `libsrt`.

The preset builds in `Release` mode and strips the module after linking, so
the output is a production binary of about 6 MB with no debug info. To keep
debug symbols, configure with `-DSTRIP_PLUGIN=OFF`, or use a
`RelWithDebInfo` build, which is never stripped.

### Windows

Prerequisites (64-bit Windows 10/11):

- Visual Studio 2022 or the Build Tools for Visual Studio 2022 with the
  **Desktop development with C++** workload (MSVC v143 and a Windows 10 SDK
  10.0.20348 or newer).
- CMake 3.28 or newer (`winget install Kitware.CMake`; the copy bundled with
  Visual Studio is also picked up).
- Git (`winget install Git.Git`).
- NSIS 3 for the installer (`winget install NSIS.NSIS`).

Then, from a PowerShell prompt in the repository:

```powershell
.\scripts\build-windows.ps1 -Installer
```

The script checks the prerequisites, runs `cmake --preset windows-x64`,
builds the `Release` configuration and the `installer` target. The first
configure downloads into `.deps\` the pre-built OBS dependencies (obs-deps,
which provide FFmpeg and libsrt), the Qt package the OBS build system
expects, and the OBS Studio sources listed in `buildspec.json`, and builds
libobs from them (SHA-256 checked; a few hundred MB and a few minutes, once).
The SRTLA, spdlog and wepoll sources are fetched with Git as on Linux.

Outputs:

- `build_x64\Release\ctrlirl-obs-srtla-source.dll` — the plugin module.
- `release\ctrlirl-obs-srtla-source-<version>-windows-x64-installer.exe` — the NSIS
  installer (with `-Installer`).

The same steps without the script:

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64
cmake --build build_x64 --config Release --target installer
```

`cmake --install build_x64 --config Release --prefix <dir>` stages the
plugin laid out like an OBS Studio directory (`obs-plugins\64bit\` and
`data\obs-plugins\ctrlirl-obs-srtla-source\`), which is what the installer packages.
Debug symbols are an opt-in component: add `--component DebugSymbols`.

### macOS

The release workflow builds the Apple silicon (arm64) plugin with Xcode,
using the OBS 31 development environment provisioned by
[obs-studio-devel-action](https://github.com/norihiro/obs-studio-devel-action),
and OpenSSL 3 from Homebrew. Intel macOS is not targeted any more: Apple
dropped x86_64 in macOS 27, GitHub Actions retires the Intel runners in
2027, and Homebrew no longer ships x86_64 OpenSSL. A local build needs
Apple Silicon with Xcode, CMake 3.28 or newer, Homebrew OpenSSL 3, and
matching OBS/libobs and FFmpeg development files for OBS 31. Provide their
CMake and pkg-config paths as needed:

```sh
brew install cmake pkg-config openssl@3
cmake -S . -B build -G Xcode \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0 \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DCMAKE_PREFIX_PATH="<OBS development prefix>"
cmake --build build --config Release --parallel
```

The plugin is produced as `ctrlirl-obs-srtla-source.plugin`; its locale files are
embedded in `Contents/Resources/locale`. The release installer also includes
third-party notices in `Contents/Resources/licenses`.

## WebSocket SRT statistics

With obs-websocket 5 loaded (included in OBS 28+), the plugin registers the
`ctrlirl-obs-srtla-source` vendor and the read-only `GetSrtStats` request. Poll it using
`CallVendorRequest`, supplying the OBS source name:

```json
{
  "requestType": "CallVendorRequest",
  "requestData": {
    "vendorName": "ctrlirl-obs-srtla-source",
    "requestType": "GetSrtStats",
    "requestData": { "sourceName": "SRTLA Source" }
  }
}
```

The vendor `responseData` contains `success`, `sourceName`, and `connected`.
While connected it also includes a `stats` object with native libsrt field
names:

- Receive totals: `pktRecvTotal`, `pktRecvUniqueTotal`, `byteRecvTotal`,
  `byteRecvUniqueTotal`.
- Loss/drop totals: `pktRcvLossTotal`, `byteRcvLossTotal`, `pktRcvDropTotal`,
  `byteRcvDropTotal`, `pktRcvUndecryptTotal`.
- Retransmissions and late arrivals: `pktRcvRetrans`, `pktRcvBelated`.
- Control packet totals: `pktSentACKTotal`, `pktSentNAKTotal`.
- Rates: `mbpsRecvRate`, `mbpsBandwidth` (megabits/second), `msRTT`
  (milliseconds), and `msTimeStamp` (connection age in milliseconds).
- Reordering: `pktReorderDistance`, `pktReorderTolerance`.
- Receive buffer: `pktRcvBuf`, `byteRcvBuf`, `msRcvBuf`,
  `byteAvailRcvBuf`, and negotiated receive latency `msRcvTsbPdDelay`.

Queries never clear SRT statistics: counters (including `pktRcvRetrans` and
`pktRcvBelated`) and `mbpsRecvRate` cover the current connection since it
started. To calculate a recent bitrate, take the difference between byte
counters over your polling interval. Buffer values and RTT are instantaneous.
Counters restart when the sender reconnects or the source settings change.
SRT loss counts include recoverable gaps; drop counts describe packets that
missed their delivery deadline. These are SRT connection statistics after
the SRTLA relay, not per-link bonding metrics.

An idle or disconnected source returns `success: true, connected: false`
without a `stats` object. Invalid names, wrong source types, and SRT query
failures return `success: false` with an `error` string inside the vendor
response; clients should check it even if `CallVendorRequest` itself succeeds.
No passphrase or stream ID is exposed. Without obs-websocket the source
continues to work normally; only the vendor request is disabled.

## Test

`test/e2e.sh` runs end-to-end tests against the built plugin without starting
OBS. Each case streams a generated clip through the real SRTLA path
(`ffmpeg` → SRT → `srtla_send` → plugin). A headless OBS host
(`test/harness.cpp`) loads the module and records every frame the plugin
passes to OBS:

```sh
./test/e2e.sh                          # tests build_x86_64/ctrlirl-obs-srtla-source.so
./test/e2e.sh path/to/ctrlirl-obs-srtla-source.so reconnect   # one case, another build
```

The cases cover H.264/HEVC, 8/10-bit, 4:2:0/4:2:2 and the swscale fallback,
HDR (HLG), and mono, stereo and 5.1 audio, plus downmixed 5.0 and 3.0.
They also test reconnecting, destroying a source mid-stream, changing the
port, and running two sources at once. Security cases check an encrypted
stream, mismatched key lengths, wrong, missing and invalid passphrases, and
a matching and a wrong stream ID. The suite also fails if update or
destroy blocks for more than 500 ms.

The harness also emulates the obs-websocket vendor API and polls `GetSrtStats`
during streaming and reconnection. It checks registration/unregistration,
invalid requests, the stats schema, non-resetting counters, disconnected
responses, and isolation between sources. The `websocket-unavailable` case
verifies playback without obs-websocket.

The tests need `ffmpeg` with SRT, libx264 and libx265 support, plus the
normal build tools. On the first run the script builds the harness, fetches
and builds `srtla_send` at the pinned SRTLA revision, and generates the clips
in `build_e2e/`, which later runs reuse. A full run takes about two minutes.
Per-case logs are kept in `build_e2e/logs/`.

For a live obs-websocket 5 integration check, run the Bun test against OBS
with the plugin loaded and an SRTLA source configured:

```sh
OBS_WEBSOCKET_URL=ws://127.0.0.1:4455 \
OBS_WEBSOCKET_PASSWORD=your-password \
OBS_SRTLA_SOURCE_NAME="SRTLA Source" \
bun test test/websocket.test.ts
```

`OBS_WEBSOCKET_PASSWORD` may be omitted when authentication is disabled.
`OBS_SRTLA_SOURCE_NAME` defaults to `SRTLA Source`. If
`OBS_WEBSOCKET_URL` is not set, the integration tests are skipped.

## Install into OBS

### Linux

These steps are for a native Linux OBS installation. Flatpak and Snap builds
are sandboxed and need a package-specific plugin installation method.

For a system-wide installation on Debian or Ubuntu systems, install the
release `.deb` matching your architecture (`amd64` for x86_64, `arm64` for
aarch64 boards) or build one yourself with
`./scripts/package-deb.sh` (it reads the version from `buildspec.json` and
writes `release/ctrlirl-obs-srtla-source-linux-<arch>-<version>.deb`):

```sh
sudo apt install ./ctrlirl-obs-srtla-source-linux-x86_64-<version>.deb
```

The package installs the module into the multiarch OBS plugin directory
(`usr/lib/<triplet>/obs-plugins/`) and its locale and license files under
`usr/share/obs/obs-plugins/`, like the OBS plugin packages of the distros.
It declares no dependencies beyond the C and C++ runtime, because a loaded
plugin only needs the libobs, FFmpeg and OpenSSL libraries OBS itself brings
along. Remove it with `sudo apt remove ctrlirl-obs-srtla-source`.

For a per-user installation, build first (see above), then install the module
and its locale files (English and Czech) into the per-user OBS plugin directory:

```sh
PLUGIN_DIR="$HOME/.config/obs-studio/plugins/ctrlirl-obs-srtla-source"
install -Dm755 build_x86_64/ctrlirl-obs-srtla-source.so \
  "$PLUGIN_DIR/bin/64bit/ctrlirl-obs-srtla-source.so"
install -Dm644 -t "$PLUGIN_DIR/data/locale" data/locale/*.ini
```

`./scripts/install.sh` performs the same steps and can be run from any
directory — it resolves all paths relative to the repository root and reports
a clear error if the plugin has not been built yet.

OBS shows the plugin in Czech when its interface language is set to Czech,
and falls back to English for any missing text.

Close and restart OBS after installing or updating the plugin. To remove this
user-local installation, close OBS and remove
`~/.config/obs-studio/plugins/ctrlirl-obs-srtla-source`.

### Windows

Run the installer. It requires administrator rights, refuses to continue while
`obs64.exe` is running, and proposes the OBS Studio folder recorded in the
registry by the OBS installer (default `C:\Program Files\obs-studio`); any
folder containing `bin\64bit\obs64.exe` can be selected, including a portable
OBS. It installs:

- `<OBS>\obs-plugins\64bit\ctrlirl-obs-srtla-source.dll`
- `<OBS>\data\obs-plugins\ctrlirl-obs-srtla-source\locale\en-US.ini`
- `<OBS>\data\obs-plugins\ctrlirl-obs-srtla-source\licenses\*.txt` (third-party
  license notices) and the uninstaller.

It registers under _Apps & features_ as "Ctrl-IRL OBS SRTLA Source (OBS Studio
plugin)"; `/S` performs a silent install (`/D=<OBS dir>` overrides the
folder). To remove the plugin use _Apps & features_ or run the uninstaller in
the plugin data folder.

Without the installer, `.\scripts\build-windows.ps1 -InstallToObs` (from an
elevated prompt, OBS closed) copies the build output into the OBS folder
found in the registry, or into `-ObsDir <folder>`.

The receiver listens on the SRTLA UDP port only — SRT terminates on a
loopback listener that never touches the network. Allow `obs64.exe` through
the Windows firewall for inbound UDP on the SRTLA Listen Port, or the SRTLA
sender cannot reach it; no separate SRT port needs opening.

### macOS

The release installer targets Apple silicon (arm64). Double-click the
downloaded `ctrlirl-obs-srtla-source-macos-arm64-<version>-installer.pkg` and follow
the installer. It installs the plugin into the OBS plugin directory of the
user who runs the installer and asks for that account's password:

```sh
# The same, from the command line (installs for the console user):
sudo installer -pkg "ctrlirl-obs-srtla-source-macos-arm64-<version>-installer.pkg" -target /
```

The package is unsigned, so the first time, right-click the file, choose
*Open* and confirm the Gatekeeper prompt.

From a local build there is no installer package; copy the bundle into the
per-user OBS plugin directory yourself:

```sh
mkdir -p "$HOME/Library/Application Support/obs-studio/plugins"
ditto build/RelWithDebInfo/ctrlirl-obs-srtla-source.plugin \
  "$HOME/Library/Application Support/obs-studio/plugins/ctrlirl-obs-srtla-source.plugin"
```

Restart OBS after installing or updating. To remove the plugin, close OBS and
remove `~/Library/Application Support/obs-studio/plugins/ctrlirl-obs-srtla-source.plugin`.

## Check that the plugin loaded
1. In OBS, open **Help → Log Files → View Current Log**.
2. Search the current log for `ctrlirl-obs-srtla-source`. A successful load includes
   `plugin loaded`; a load failure is reported with a module-loading error.
3. In the **Sources** dock, click **+** and check that **SRTLA Source** appears
   in the input sources list. Add it to a scene to open its properties.
4. Set **SRTLA Listen Port (UDP)** to the port your SRTLA sender targets, and
   make sure that UDP port is reachable (firewall, port forwarding).
5. Check the OBS log again after adding the source. It should contain
   `listening for SRTLA on UDP port <port>`. If the port is already in use,
   the log shows `could not bind SRTLA UDP port` instead.
6. Start the SRTLA sender. The log should show `srtla: ... Group registered`
   and `Connection registration` for each bonded link. A single
   `Connection registration failed: No group found` line right before this
   is normal, because senders probe with REG2 before registering. Confirm
   decoded audio meters or video in the preview.

If OBS does not load the module, first make sure OBS is fully restarted and
that the plugin was built for the same architecture and compatible native OBS
installation. On Linux, inspect unresolved shared-library dependencies with:

```sh
ldd build_x86_64/ctrlirl-obs-srtla-source.so
```

Every listed dependency should resolve to a library path rather than `not
found`. On Windows the module depends on `obs.dll`, the `av*-*.dll`/`sw*-*.dll`
FFmpeg libraries and `srt.dll` from OBS's `bin\64bit` folder; the plugin must
be built against the same OBS major version that loads it (`buildspec.json`
pins the OBS sources used for libobs).

## Source settings

- **SRTLA Listen Port (UDP):** port exposed to the SRTLA sender; defaults to
  `5000`. Each SRTLA source needs its own port.
- **SRT Passphrase:** enables SRT AES encryption. The sender must be set to
  the same passphrase (10 to 79 characters), for example
  `srtla://<ip>:<port>?passphrase=<passphrase>` in Moblin or IRL Pro. Senders
  with a different passphrase, and unencrypted senders, are rejected. Leave it
  empty to accept only unencrypted streams. If the passphrase is too short or
  too long, the source logs an error and accepts no streams.
- **Encryption Key Length:** AES-128, AES-192, AES-256 (default), or chosen by
  sender. It only applies when a passphrase is set. If the sender sets its own
  key length explicitly, SRT may use the sender's value instead; the log shows
  the key length in effect.
- **Required Stream ID:** if set, only senders whose SRT stream ID is exactly
  this value are accepted, e.g. `srtla://<ip>:<port>?streamid=<publish-key>`.
  Leave it empty to accept any stream ID. This is an access key, not
  encryption; combine it with a passphrase for confidentiality.

Settings are applied when the properties dialog is confirmed. Changing any
setting stops the current receiver and starts it again, so the sender
reconnects under the new rules. The plugin stops its receiver and worker
threads when the source is removed.

### Security notes

SRTLA itself adds no authentication or encryption; both are handled by SRT
end to end between the sender and the plugin. The embedded SRTLA receiver only
relays SRT packets, but it sees SRT rejections: a source IP that fails the
passphrase or stream ID check 5 times within 60 seconds cannot register new
SRTLA groups for 60 seconds.

The OBS log shows `SRT stream connected (AES-256 encrypted)` or
`(unencrypted)` for each stream. A wrong or missing passphrase appears as
`srtla: ... SRT connection rejected before established`, and a wrong stream
ID as `rejected SRT stream: stream ID "..." does not match`.

### Audio glitches and stream robustness

Packet loss and reordering on bonded links surface as audio glitches. The
plugin repairs decoder timing instead of letting drift accumulate:

- **Keyframe gating.** Video decoding starts at the first keyframe: frames
  before it, and all audio while the video is still unprimed, are dropped.
  Audio-only streams start immediately.
- **Gap handling.** Small PTS discontinuities (up to 70 ms) pass through.
  Larger ones are bridged by inserting concealment silence (a low-level
  dithered signal around −80 dBFS, not bare zeros) and holding the timing
  anchor. A discontinuity larger than 2 seconds resets the timing anchor and
  flushes the audio decoder to re-sync.
- **Corrupt-audio recovery.** After 10 consecutive audio decode errors the
  audio decoder is flushed to clear its buffers; video is never flushed, so a
  glitch never blanks a whole GOP.
- **Visibility.** Repairs are logged to the OBS log, for example
  `audio: ... decoding errors, flushing decoder` and
  `audio: ... s discontinuity, resetting timing anchor`. The
  `GetSrtStats` numbers (missing/reordered/late packets, backoff) show
  whether the sender's links are the cause.

### Bonded-link reordering

Bonded links deliver SRT packets out of order. The plugin's SRT listener sets
a reorder tolerance (`SRTO_LOSSMAXTTL` = 40 packets), as the BELABOX SRTLA
documentation requires for receivers, so SRT does not request retransmission
of packets that are only late. The plugin uses upstream Haivision libsrt
rather than the BELABOX-patched fork, which BELABOX recommends to reduce
retransmissions further. The SRT latency is negotiated to the larger of the
sender's and receiver's values, so set it on the sender.

## Releases

`.github/workflows/release.yml` builds every push and pull request to `main`
for Linux x86_64, Linux arm64, Windows x64 and macOS arm64, and runs the
end-to-end tests on Linux x86_64.

Releases are versioned with [semantic-release](https://semantic-release.dev)
from the conventional-commit messages since the last release tag: `fix:`
commits bump the patch version, `feat:` commits the minor version and a
`BREAKING CHANGE` the major version. A push to `main` whose commits do not
carry a releasable message produces no new version.

```sh
git commit -m "feat: add GetSrtStats vendor request"
```

The workflow computes the next version and writes it into `buildspec.json`
for the build, so the plugin and installer carry that version. It then
publishes a GitHub release with generated notes — which also creates the
`vX.Y.Z` tag — and these assets:

- `ctrlirl-obs-srtla-source-linux-<arch>-<version>.tar.gz`: per-user plugin layout
  (`ctrlirl-obs-srtla-source/bin/64bit/*.so` and `ctrlirl-obs-srtla-source/data/`). Extract it
  into `~/.config/obs-studio/plugins/`.
- `ctrlirl-obs-srtla-source-windows-x64-<version>-installer.exe`: NSIS installer.
- `ctrlirl-obs-srtla-source-windows-x64-<version>.zip`: the same files laid out like
  the OBS Studio folder (`obs-plugins\64bit\`, `data\obs-plugins\`).
- `ctrlirl-obs-srtla-source-macos-arm64-<version>-installer.pkg`: Apple silicon
  installer; it installs the plugin for the user who runs it.
- `SHA256SUMS.txt`.

The tag is created together with the release after the builds succeed, so a
failed build leaves no tag behind. Fix the problem and push the fix; the next
release then versions the combined changes.

## License

The plugin statically embeds irlserver/srtla, which is licensed under the
GNU Affero General Public License v3.0. The combined plugin binary is therefore
covered by AGPL-3.0; OBS Studio's GPL-2.0-or-later licensing permits this
combination. If you distribute the plugin, or offer it to users over a
network, you must also provide the corresponding source code of the plugin
and of the embedded SRTLA revision under AGPL-3.0 terms. The upstream license
text is fetched with the sources at
`build_x86_64/_deps/srtla-src/LICENSE`.

On Linux and macOS the plugin also statically embeds Haivision libsrt
(MPL-2.0, license at
`build_x86_64/srt_external-prefix/src/srt_external/LICENSE`) and links
against the system OpenSSL 3 `libcrypto` (Apache-2.0). On Windows it
statically embeds wepoll (BSD-2-Clause) and links dynamically to OBS's
libsrt. All of these licenses
are compatible with distributing the combined binary under AGPL-3.0. When
distributing it, include their license notices and make the libsrt source for
the embedded release available. `cmake --install` and the Windows installer
place the srtla, spdlog, libsrt and (Windows) wepoll license texts in the
plugin's data directory under `licenses/`.
