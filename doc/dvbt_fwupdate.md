# Automatic firmware updates for the DVB-T images (dvbt_fwupdate)

The `*_dvbt` images (`plutoskyr2_dvbt`, `libre_dvbt`) carry `dvbt_fwupdate`, which checks a signed
manifest on `ad7np.us`, downloads a newer image's changed files, and installs them in a maintenance
window when the transmitter has been idle. A new image runs as a trial: it must pass a health
check or it is rolled back, by itself or, if it never gets that far, by U-Boot.

It never interrupts a transmission: nothing is downloaded, installed or rebooted while the DVB-T
TX core is enabled (CTRL bit 0 at `0x43C40000`) or the AD9361 TX LO is powered up
(`out_altvoltage1_TX_LO_powerdown` = 0). A download in progress is abandoned when TX starts.

## Pieces

| Piece | Where |
|---|---|
| Updater (busybox sh) | `app/dvbt/fwupdate/dvbt_fwupdate` -> `/usr/sbin/dvbt_fwupdate` |
| Init script | `package/dvbt/S99zfwupdate` (after `S99dvbt`) runs `dvbt_fwupdate service` |
| Public keys | `app/dvbt/fwupdate/pubkey.pem` (ed25519) and `pubkey_mldsa87.pem` (ML-DSA-87) -> `/etc/dvbt_fwupdate/` |
| Board id | defconfig name -> `/etc/dvbt_fwupdate/board` (`package/dvbt/dvbt.mk`) |
| Settings | `/boot/dvbt/fwupdate.conf`; example in `/etc/dvbt_fwupdate/fwupdate.conf.example` |
| State (FAT, read by U-Boot) | `/boot/dvbt_update/`: `staging/`, `backup/`, `pending`, `tried`, `installed.json`, `attempts` |
| U-Boot rollback hook | `uenvcmd=run fwupdate_boot` and `fwupdate_boot=` appended to `sdimg/uEnv.txt` by `board/tezuka/common/postimage-dvbt.sh` |
| Status | `/tmp/dvbt_fwupdate.json`, detail log `/tmp/dvbt_fwupdate.log` |
| Events | `/boot/dvbt/access.log` (shown by the dashboard's access log), user `fwupdate` |
| Release tools | `tools/fwupdate/fw_keygen.sh`, `fw_stage.sh`, `fw_publish.sh`, `fw_sign.sh`; CI job `fwupdate` (unsigned) in `.github/workflows/main.yml` |

Without both public keys in the image, or without a board id, the updater only reports an error in
its status file.

## Settings: /boot/dvbt/fwupdate.conf

`key=value` lines; anything missing takes the default. Re-read every minute.

| Key | Default | Meaning |
|---|---|---|
| `mode` | `check` | `off`; `check` = poll and report only; `auto` = also download and install |
| `url` | `https://ad7np.us/tezuka/dvbt/manifest.json` | Manifest; its signatures are `<url>.sig` and `<url>.mldsa87.sig` |
| `interval_h` | `6` | Hours between checks (plus 0-10 min random) |
| `window` | `03:00-05:00` | Local install window, may wrap past midnight, or `any` |
| `tz` | `PST8PDT,M3.2.0,M11.1.0` | POSIX TZ string for the window |
| `idle_min` | `30` | Minutes TX must have been idle before an install |
| `confirm_timeout_s` | `600` | Time a new image has to pass its health check |
| `max_attempts` | `2` | Installs of one build before it is skipped for good |
| `board` | from the image | Manifest board key override |

A board at a site that should update itself needs `mode=auto`; the image default only checks.

The window needs the time of day. The images run chrony, but a board without an NTP source boots
at 1970; then the `Date:` header of the last manifest download (kept as an offset from uptime) is
used. That header is not authenticated (busybox wget does not check TLS certificates); it can only
move the install time, never what is installed, and the TX checks still apply.

## Manifest (served at the update URL)

```json
{
  "format": 1,
  "build": 2026120620,
  "version": "v0.3.24-52-gda473be",
  "released": "2026-12-06T20:00:00Z",
  "boards": {
    "plutoskyr2_dvbt": {
      "os_version": "v0.3.24-52-gda473be",
      "files": [
        {"name": "uImage", "size": 4667285, "sha256": "<64 hex>", "url": "2026120620/plutoskyr2_dvbt/uImage"}
      ]
    },
    "libre_dvbt": { "os_version": "...", "files": [ ... ] }
  }
}
```

- The manifest carries two signatures of its exact bytes, and a board accepts it only when both
  verify: `manifest.json.sig`, raw ed25519 (64 bytes), and `manifest.json.mldsa87.sig`, raw
  ML-DSA-87 (FIPS 204, 4627 bytes). ML-DSA resists a future quantum computer, which would break
  ed25519 (and RSA) at any key size; ed25519 stays as a guard against a flaw in the newer
  algorithm. The board verifies both with `openssl pkeyutl -verify -rawin` (the images' OpenSSL
  3.6 has ML-DSA) and the keys baked into the image, then checks each file's size and SHA-256
  against the signed manifest. HTTPS is not relied on.
- `build` is a number that only goes up; a board installs only a build larger than the one recorded
  in `installed.json`, so an old signed manifest cannot be replayed to downgrade it.
- `os_version` is the image's `VERSION` (`/etc/os-release`). It tells a trial boot of the new image
  from a boot of the backup.
- `url` is relative to the manifest's directory (or absolute `http(s)://`), so a release tree can be
  served from anywhere, for example a test server on the LAN.
- `name` must be one of `uImage uramdisk.image.xz devicetree.dtb uEnv.txt system_top.bin
  dvbt_top.bin tezuka_top.bin`. `BOOT.bin` (FSBL + U-Boot) is never updated: a bad one cannot be
  rolled back without a site visit.

## Signing keys

Two private keys, `fwupdate_ed25519.pem` and `fwupdate_mldsa87.pem`, live in one key directory
(for example `C:\Users\<you>\.tezuka_fwupdate`) on the release PC and in its offline backup: not
in the repository and not on GitHub. `.gitignore` ignores `*.pem` except the two public keys in
`app/dvbt/fwupdate/`; `fw_keygen.sh`, `fw_publish.sh` and `fw_sign.sh` refuse a key directory
inside the work tree; and the CI `fwupdate` job fails if any tracked file holds a private key.
Keep an offline backup of the directory (password manager or an encrypted USB stick): images
trust only these keys, and boards in the field can be moved to new ones only by an update signed
with the old ones (whose image carries the new public keys) or by reflashing their SD card.

ML-DSA needs OpenSSL 3.5 or newer on the release PC; Ubuntu 24.04 has 3.0. The tools run the
OpenSSL named by `OPENSSL`, for example Buildroot's own (`output/<board>/host/bin/openssl`, 3.6),
or a copy of it with its `host/lib/libssl.so*` and `libcrypto.so*` behind a small wrapper that
sets `LD_LIBRARY_PATH`, so a Buildroot rebuild cannot remove it.

One-time: create the keys outside the repository. `fw_keygen.sh` keeps a key that is already in
the directory and writes the public halves to `app/dvbt/fwupdate/pubkey.pem` and
`pubkey_mldsa87.pem`; commit them, and build the images.

```bash
OPENSSL=/path/to/openssl-3.5+ tools/fwupdate/fw_keygen.sh /mnt/c/Users/<you>/.tezuka_fwupdate
```

## Publishing a release: CI builds, the release PC signs

GitHub Actions builds the release but cannot sign it, so a compromised workflow, action or GitHub
account cannot push firmware to boards: they ignore a manifest without a valid signature.

1. **CI.** `.github/workflows/main.yml` builds the `*_dvbt` boards; each of their matrix jobs also
   runs `tools/fwupdate/fw_stage.sh`, which checks the image (not `-dirty`, has `dvbt_fwupdate`,
   its two public keys are the repository's, `uEnv.txt` has the rollback hook) and uploads the files
   the updater may replace as the artifact `fwstage-<board>`. The `fwupdate` job then (on pushes
   to `feat/plutoskyr2-dvbt`, SemVer tags, and manual runs with `fwupdate` ticked):
   - fails if a private key is tracked, or if one of `plutoskyr2_dvbt`, `libre_dvbt`,
     `plutoplus_dvbt` was not built in the run (the manifest replaces the previous one, so it
     lists every board);
   - picks the build number: UTC `YYYYMMDDHH`, or one more than the published manifest's build;
   - runs `fw_publish.sh -n`, which writes the release tree with an unsigned `manifest.json`
     (including the git commit), kept 30 days as the artifact `fwupdate-release`. The run's
     summary shows the commands for the next step.
2. **Release PC.** Download and sign:

   ```bash
   gh run download <run id> -R <owner>/tezuka_fw -n fwupdate-release -D /tmp/fwpub
   OPENSSL=/path/to/openssl-3.5+ tools/fwupdate/fw_sign.sh -k /mnt/c/Users/<you>/.tezuka_fwupdate /tmp/fwpub
   ```

   `fw_sign.sh` checks that every listed file is there with its size and SHA-256 and that nothing
   else is, that the keys are those of `app/dvbt/fwupdate/pubkey*.pem`, and that the build is newer
   than the published one (`-u URL` for another server, `-u ''` offline). It shows the build,
   commit and per-board versions and asks before signing. Look at the commit: it is what you are
   vouching for. It writes both signatures and verifies them.
3. **Upload** `/tmp/fwpub` to the web directory of the URL (`.../tezuka/dvbt/`): the `BUILD/`
   directory first, `manifest.json` and its two `.sig` files last, for example
   `rsync -rt /tmp/fwpub/<build> host:/path/tezuka/dvbt/` and then
   `rsync -rt --delay-updates /tmp/fwpub/manifest.json* host:/path/tezuka/dvbt/`.
   Old `BUILD/` directories can be removed once no board needs them.

`FWUPDATE_URL` (a repository variable, optional) changes the manifest URL CI reads the published
build from; the default is `https://ad7np.us/tezuka/dvbt/manifest.json`. No secret is needed.

## Publishing a release by hand

The same tools work entirely on the release PC, after building the images from a clean tree:

```bash
OPENSSL=/path/to/openssl-3.5+ tools/fwupdate/fw_publish.sh -k /mnt/c/Users/<you>/.tezuka_fwupdate \
    -o /tmp/fwpub plutoskyr2_dvbt=output/plutoskyr2_dvbt libre_dvbt=output/libre_dvbt
```

Each board is a Buildroot output directory (`BOARD=DIR`) or a directory made by `fw_stage.sh`.
With `-k` (the key directory) it signs at the end through `fw_sign.sh` without asking; `-n`
leaves it unsigned. It refuses `-dirty` images (`-f` overrides), images without `dvbt_fwupdate`,
images whose public keys are not the repository's, and `uEnv.txt` without the rollback hook. `-b BUILD` sets
the build number (default UTC `YYYYMMDDHH`); it must be larger than the published one, including
builds made by CI. Upload as in step 3 above. List every board in each release; the manifest
replaces the previous one.

## What happens on the board

The service loop wakes every minute and samples the TX state (for `idle_min`).

1. **Check** (every `interval_h`): download the manifest and signature to `/tmp`, verify, compare
   the build. If this board's files already match `/boot` (an image loaded by hand), the build is
   recorded as installed without a reboot. Otherwise `FW_AVAILABLE` is logged once.
2. **Stage** (`mode=auto`, TX idle): download only the files whose SHA-256 differs from `/boot` into
   `/boot/dvbt_update/staging` at nice 19, check size and SHA-256 (`FW_STAGED`). `/boot` must have
   room for them (the PlutoSky R2 card had 56 MB free; a typical update is `uImage`,
   `uramdisk.image.xz` and `uEnv.txt`, about 31 MB). The previous backup is deleted if space is short.
3. **Install** (inside `window`, TX idle for `idle_min` and idle now): re-verify the staged files,
   write `pending` (build, versions, file list), delete `tried`, then for each file `mv` the current
   one to `backup/` and the staged one into `/boot`; `sync`; `FW_INSTALL`; `reboot` once TX is idle.
   The moves are renames on the same FAT file system: no extra space, and a power cut leaves every
   file either old (in `/boot`) or saved (in `backup/`).
4. **Trial boot**: U-Boot sees `pending` without `tried`, boots the new files and writes `tried`
   (`fatwrite`). In Linux, `S99zfwupdate` finds `pending` with the running `VERSION` equal to its
   `os_version` (and writes `tried` itself if U-Boot did not), logs `FW_TRIAL`, and runs the health
   check every 10 s:
   - the DVB-T TX core is present (the bitstream loaded),
   - `dvbt_tx_daemon` runs, and `dvbt_rx_daemon` if the RX core is present,
   - TCP 8089 is listening,
   - the update URL is reachable (the network works as it did before the install).

   Healthy for 60 s in a row: `installed.json` is written, `pending` and `tried` are deleted,
   `FW_CONFIRMED`. `backup/` stays until the next update needs the space.
5. **Rollback by Linux**: not healthy within `confirm_timeout_s`: `FW_ROLLBACK`, the backup files
   are moved back (files the update added are deleted), `pending`/`tried` are deleted, and the board
   reboots once TX is idle.
6. **Rollback by U-Boot**: if the trial boot never confirmed (kernel panic, hang until the watchdog
   fires, power cut), the next boot finds `pending` and `tried`: `fwupdate_boot` loads `kernel_image`,
   `ramdisk_image`, `devicetree_image` and `bitstream_image` from `/dvbt_update/backup/` where a
   backup exists. The old image's `dvbt_fwupdate` then sees `pending` with a different `VERSION`,
   moves the backup files back into place (no reboot needed) and logs `FW_ROLLBACK`.

Each install counts an attempt for its build (`/boot/dvbt_update/attempts`); after `max_attempts`
the build is skipped (status `skipped`) until a newer one is published.

### Limits

- U-Boot can only roll back after a boot that it marked `tried`. If `fatwrite` fails and the new
  kernel hangs before user space, the board keeps booting it until someone power-cycles it with the
  SD card fixed. `/boot/dvbt_update/tried` of 1 byte was written by U-Boot (2 bytes: by Linux), which
  shows whether the U-Boot side works on a given board.
- A new `uEnv.txt` that breaks U-Boot itself is not covered; neither is `BOOT.bin` (never updated).
- The watchdog (`S15watchdog`) only runs once user space is up.

## Commands

```sh
dvbt_fwupdate status        # status JSON, and pending trial if any
dvbt_fwupdate check         # check now, list the files that would change
dvbt_fwupdate stage         # check and download/verify now (TX must be idle)
dvbt_fwupdate install       # check, stage, install and reboot if inside the window
dvbt_fwupdate install --now # same, ignoring the window (never while TX is on)
dvbt_fwupdate confirm       # accept a pending trial by hand
dvbt_fwupdate rollback      # restore the backup of a pending trial (then reboot by hand)
```

Events in `/boot/dvbt/access.log`: `FW_AVAILABLE`, `FW_STAGED`, `FW_INSTALL`, `FW_TRIAL`,
`FW_CONFIRMED`, `FW_ROLLBACK`, `FW_SKIP`, `FW_BAD_SIGNATURE`, `FW_ERROR`. Network failures go only
to the status and `/tmp/dvbt_fwupdate.log`, so a board without Internet does not fill the log.

## Dashboard button

The dashboard's Versions page (`Dashboard/pages2.jsx`) shows the updater's status under the GitHub
check, with **Check update server** and **Install update**. They call `dvbt_tx_daemon`:

- `GET /api/admin/fwupdate`: `{"ok", "installed", "on_air", "status": <the status JSON>}`.
- `POST /api/admin/fwupdate` with `{"action":"check"}` or `{"action":"install"}`: starts
  `dvbt_fwupdate check` or `dvbt_fwupdate install --now` in the background and returns at once.

Both need a paired admin device. Install is refused (409) while the transmitter is on air and is
logged as `FW_INSTALL_REQ`; the updater's own checks (signatures, sha256, TX idle, trial boot and
rollback) apply as with the command. The button is enabled when the status is `available` or
`staged`, which means the update server (`url`, not GitHub) has a newer signed build for this board.

## First deployment

The updater can only replace an image that already has it. Load the first image with it by hand
(`doc/plutoskyr2_dvbt_build.md`, section 3), then on boards that should update themselves:

```sh
printf 'mode=auto\n' > /boot/dvbt/fwupdate.conf && sync
```

## Testing with a LAN server

Publish to a directory, serve it (`python -m http.server 8765` in that directory on the PC), and
point a bench board at it with `url=http://<pc>:8765/manifest.json` and `window=any`. The script's
logic was exercised on a PlutoSky R2 in a `/tmp` sandbox (fake `/boot`, reboot stubbed out):
check, stage, install, trial confirm, rollback by health check, rollback after a backup boot,
tampered manifest, build replay, window and TX-busy deferral.
