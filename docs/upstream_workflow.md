# Upstream workflow: where DVB-T work goes

DVB-T work lands in three repositories. All branches live on one fork, `cpicoto/tezuka_fw`, and each pull request goes to the repository that owns that piece of work.

| Repository | Owns | PR base |
|---|---|---|
| [F5OEO/maia-sdr](https://github.com/F5OEO/maia-sdr) | FPGA source: the DVB-T RX/TX cores and a `dvbt` HDL project (`maia-hdl/projects/...`) | `main` |
| [F5OEO/tezuka_fw](https://github.com/F5OEO/tezuka_fw) | The Buildroot firmware: `package/dvbt`, the `*_dvbt` board variants, generic board fixes | `main` |
| [ne0phaze/tezuka_fw](https://github.com/ne0phaze/tezuka_fw) | The working DVB-T tree, the board-variant trial, and WW7ATS-only extras | `dvbt-fork` |

```mermaid
flowchart TB
    fork["cpicoto/tezuka_fw<br/>(all branches)"]
    fork --> maia["F5OEO/maia-sdr<br/>DVB-T RX/TX cores<br/>dvbt FPGA project"]
    fork --> tez["F5OEO/tezuka_fw (main)<br/>generic board fixes<br/>package/dvbt (off by default)<br/>libre_dvbt, plutoskyr2_dvbt, plutoplus_dvbt"]
    fork --> wade["ne0phaze/tezuka_fw (dvbt-fork)<br/>variant layout trial<br/>bench tools<br/>WW7ATS-only extras"]
    maia -- "dvbt.xsa per board" --> tez
    tez -- "Wade merges main" --> wade
```

Work flows right to left in time: a change is tried in `dvbt-fork` and tested on real boards first, then sent to F5OEO as small PRs. Pieces that only make sense for the WW7ATS repeater can stay in `dvbt-fork`.

## Local clone setup

One clone with three remotes. `origin` is the only one you push to; the other two have their push URL set to `no-push` so a stray `git push` fails instead of going to someone else's repo.

```bash
git clone https://github.com/cpicoto/tezuka_fw.git && cd tezuka_fw
git remote add f5oeo https://github.com/F5OEO/tezuka_fw.git
git remote add ne0phaze https://github.com/ne0phaze/tezuka_fw.git
git remote set-url --push f5oeo no-push
git remote set-url --push ne0phaze no-push
git fetch --all
git branch -f dvbt-fork ne0phaze/dvbt-fork && git branch -u ne0phaze/dvbt-fork dvbt-fork
```

`cpicoto/tezuka_fw`, `ne0phaze/tezuka_fw` and `F5OEO/tezuka_fw` are one GitHub fork network, so a branch pushed to `origin` can be opened as a PR against either upstream.

## Branch rules

| Work for | Start from | Push to | Open PR against |
|---|---|---|---|
| F5OEO | `f5oeo/main` | `origin` | `F5OEO/tezuka_fw:main` |
| Wade | `ne0phaze/dvbt-fork` | `origin` | `ne0phaze/tezuka_fw:dvbt-fork` |

```bash
# A change for F5OEO
git fetch f5oeo && git switch -c fix/<topic> f5oeo/main
git push -u origin fix/<topic>
gh pr create -R F5OEO/tezuka_fw -B main -H cpicoto:fix/<topic>

# A change for Wade
git fetch ne0phaze && git switch -c feat/<topic> ne0phaze/dvbt-fork
git push -u origin feat/<topic>
gh pr create -R ne0phaze/tezuka_fw -B dvbt-fork -H cpicoto:feat/<topic>
```

- Never start an F5OEO branch from `dvbt-fork`: the PR would carry the whole DVB-T tree with it.
- A change useful beyond DVB-T (board fixes, build or CI support for variants) goes to F5OEO first. Wade then merges F5OEO `main` into `dvbt-fork` and it arrives there too.
- Rebase on the PR's base right before opening it.
- The fork's own `main` mirrors F5OEO `main`; keep work on topic branches. FM ATV lives on `feat/plutoskyr2-dvbt` (the old `main` commits are kept on `archive/fmatv-main`).

## DVB-T as board variants

Tezuka already builds variants of a board from a second FPGA image: `fishball_sync_7020` is the stock FishBall 7020 with `tezuka_sync.xsa` instead of `tezuka.xsa`. Its defconfig differs from the stock one in two lines:

```
BR2_PACKAGE_BOARD_FPGA_PROJECT="tezuka_sync"
#BR2_PACKAGE_DATV=y
```

DVB-T follows the same pattern. The stock `libre`, `plutoskyr2` and `plutoplus` images are not changed; the `*_dvbt` images use DVB-T in place of DVB-S2, so nothing has to switch DVB-S2 off in the stock build.

| Piece | Where |
|---|---|
| FPGA image | `board/tezuka/<board>/bitstream/dvbt.xsa`, next to `tezuka.xsa`, committed with `update_bitstream.sh` (built from the `dvbt` project in F5OEO/maia-sdr) |
| Build config | `configs/<board>_dvbt_defconfig`: the stock defconfig with `BR2_PACKAGE_BOARD_FPGA_PROJECT="dvbt"`, `BR2_PACKAGE_DATV` off, `BR2_PACKAGE_DVBT=y` |
| Daemons | `package/dvbt/` (`Config.in`, `dvbt.mk`, start script), built from source under `app/`, modelled on `package/zynqrx` |
| Web UI and boot setup | `board/tezuka/common/overlay_dvbt`, added to `BR2_ROOTFS_OVERLAY` only in the `*_dvbt` defconfigs; replaces `install.sh` and the boot hook |
| CI | one `boards.json` entry per variant, e.g. `{"board": "libre_dvbt", "defconfig": "libre_dvbt_defconfig"}` |

Variants: `libre_dvbt` (RX + TX), `plutoskyr2_dvbt` (RX + TX), `plutoplus_dvbt` (TX only: the RX core does not fit the xc7z010).

## Order of work

1. **`dvbt-fork` (Wade):** build the variant layout above, starting with `libre_dvbt`. Remove what it replaces: `install.sh` and the boot hook, the committed daemons, ffmpeg, test-card and `.wasm` binaries, and the `sed` in `scripts/build_bitstream.sh` that disables DVB-S2. Send it to Wade as a few PRs and test each image on hardware.
2. **F5OEO/maia-sdr:** the `dvbt` FPGA project.
3. **F5OEO/tezuka_fw:** small PRs, each building and booting on its own: `package/dvbt` (off by default), then `libre_dvbt`, `plutoskyr2_dvbt`, `plutoplus_dvbt`.
4. **Generic fixes for F5OEO** can go at any time, straight from `f5oeo/main`.

Before step 3, open an issue on F5OEO/tezuka_fw describing DVB-T and asking whether F5OEO wants it in-tree as variants; if not, the variants stay in `dvbt-fork` and only generic fixes go upstream.

## Checks for every upstream PR

- With the DVB-T options off, the stock images build and behave exactly as before; DVB-S2 still works.
- No new binaries outside `board/tezuka/*/bitstream/`.
- One subsystem per PR, with a description of how it was tested on hardware.
