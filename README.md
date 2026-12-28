# flux
> Package manager for Kira Linux.

flux is a minimal package manager written in C: a single static binary that builds Kira's own software from source against **kotodama** recipes, and installs everything else natively from [Alpine Linux's package index](https://pkgs.alpinelinux.org/packages). Installed files are tracked and removable with full file-level precision, regardless of source.

---

## Design

- **Reproducible builds.** Same recipe + same source = identical output.
- **Binary cache.** Skip compilation when a valid signed binary exists locally or on the remote cache server.
- **Dependency-minimal.** Build deps are only pulled in for a package that actually needs to compile from source. A package with a cache hit, or a meta-package, never drags its build toolchain along, and a build-only dependency that was not on the system before is removed again once the install is done.
- **Transparent.** On a terminal, flux draws a live area: one line whose accent part is how far the work is, what is being downloaded (several files at once) or installed, and the last thing the work itself said. All the output of builds, scripts and tools goes to a log in `/var/log/flux` (the last 20 are kept), and a failure shows its reason, the end of that output, the log and the command to try again. Ctrl-C stops the work: the package being built or downloaded is dropped, one whose files are being copied is finished first, and the packages already installed stay. After an update, one line names the running programs that still use the old version. The accent is the one chosen in The Line. `-v` prints every step instead. Without a terminal it prints plain lines, and `NO_COLOR` is respected.
- **Scriptable.** Exit codes are stable and documented. flux works in shell scripts and CI pipelines.
- **No linked dependencies.** flux links only against libc - no libcurl, libarchive, or libssl. It shells out to `curl`, `tar`, `gzip`, `git`, `openssl`, `sha256sum`, and `minisign` for anything download/archive/crypto-shaped instead, the same way any of these would be invoked from a shell script, just from C. All of these already ship with Kira.
- **Cross-compile aware.** `flux build --cross` builds against a configured cross sysroot instead of the host.

---

## Commands

| Command | Action |
|---|---|
| `flux install [--flatpak] [--keep-build-deps] <pkg>` | Install a package: a `kira-`-prefixed name is built from a kotodama recipe, anything else is resolved against Alpine's package index. `--flatpak` installs via Flathub instead, skipping both. Packages pulled in only to compile something are removed again once the install succeeded; `--keep-build-deps` keeps them |
| `flux remove [-a] <pkg>` | Remove a package and all its installed files. `-a`/`--autoremove` also removes now-orphaned auto-installed deps |
| `flux autoremove` | Remove every installed package that's auto-installed and no longer needed by anything |
| `flux check [--files]` | Sync the local recipe repo and the Alpine package index, then report which installed packages (kotodama or Alpine) have a newer version available. Read-only. `--files` also lists installed files modified since they were installed |
| `flux upgrade` | Install whatever `flux check` found, in one batch |
| `flux history [<number>]` | List the last commands that changed the system, or the packages one of them changed. No root needed |
| `flux undo [-y]` | Revert the last command: the versions it replaced or removed come back, what it installed goes. Again: one more command back, three at most |
| `flux search <query>` | Search available recipes by name or description |
| `flux info <pkg>` | Show package details, dependencies, install status |
| `flux list [-a]` | List installed packages, sorted alphabetically. `-a`/`--auto` also includes auto-installed deps |
| `flux build [--cross] <pkg>` | Force local compilation, optionally against the cross sysroot |
| `flux cache clean [--all\|--unused] [-y]` | Delete cached binary archives (and their signatures) from `/var/cache/flux`. `--unused` (the default) keeps only the installed and current-recipe version of each installed package; `--all` empties the cache and the download scratch. The Alpine index is never touched |
| `flux version` | Print the installed flux version |
| `flux why <pkg>` | Trace the dependency chain(s) keeping a package installed |
| `flux sys check` | Report whether a newer flux, kira-base, or kernel release is available |
| `flux sys upgrade [flux\|base\|kernel] [-f] [--clean]` | Rebuild flux from the latest release tag, update kira-base's core image (musl, BusyBox, runit, eudev, curl), or download, verify and install the latest Shinigami kernel. No target does all three |
| `flux sys rollback base` | Bring back the kira-base that the last `flux sys upgrade base` replaced (run it again to return) |
| `flux sys clean kernel [--keep N] [-y]` | Remove old kernels beyond the newest N (default 2); the running kernel is never removed |
| `flux checksum-backfill` | Record checksums for packages installed before modified-file tracking existed |

---

## Package sources

flux resolves every package name against one of two sources, decided purely by the name itself:

- **`kira-*`** - always a kotodama recipe, built from source. This is Kira's own software: the distro's meta-packages, desktop environments, and anything genuinely unavailable elsewhere (vendored and renamed to fit the prefix, e.g. the Sleex DE ships as `kira-sleex`, and Kira's own desktop as `kira-the-line`).
- **everything else** - always resolved live against [Alpine Linux's package index](https://pkgs.alpinelinux.org/packages) (APKINDEX + `.apk`), natively parsed and verified by flux itself. No separate `apk` binary is ever shelled out to, and no local recipe is required.

There is no fallback between the two - a missing `kira-*` recipe is just a "package not found" error. `flux install --flatpak <pkg>` installs via Flathub explicitly, bypassing both.

`flux search` and `flux info` are kotodama-only for now - they read `flux-recipes` directly and never consult the Alpine index, so neither can describe an Alpine-only package that isn't already installed (`flux info` on an installed one still works, filling in what it can from the package database instead of a recipe).

### Install safety

Every `flux install` - one package or many, kotodama or Alpine - resolves the full dependency queue first and always shows a summary table (name, version) before asking to confirm, even for a single package with no extra dependencies. `-y` skips the prompt, not the resolution.

Every command that installs, updates or removes something is written down in `/var/lib/flux/history`, with the files it replaced, kept for the last three as hard links (no copy, so they only take room once the new version is in; readable by root only). `flux undo` puts them back without downloading or building anything. It does not take back what a package's own scripts did, nor `flux sys upgrade` (`flux sys rollback base` does that for the base), and keeps the edits made to `/etc` since. With less than 3 GB free the old files are not kept, and flux says so.

A few refusals are load-bearing, not incidental:
- **Provenance conflicts.** If an Alpine package would be installed under a name already tracked from a *different* source (kotodama's own `musl` vs Alpine's `musl`, for example), flux refuses rather than silently overwrite it. `-f` overrides this, with a loud warning even then.
- **File conflicts.** Before copying a package's files onto `/`, flux checks every path against the other installed packages' own file lists. A collision aborts the install, naming both packages and the path. A `kira-*` package and an Alpine one never collide: the first exists to stand in for the second. `-f` lets a `kira-*` package take the file over.
- **kira-base is never touched.** `musl` and `busybox` (kira-base's own bootstrap layer) are treated as always-satisfied dependencies and never queued for install, no matter what pulls them in.
- **Post-install triggers never run unasked.** An Alpine package with a `.pre-install`/`.post-install`/`.trigger` script asks for explicit confirmation before executing it as root - this is third-party code, unlike a kotodama recipe's own `%post-install`. When several packages have one, flux asks once for all of them, after the downloads and before anything is installed: `v` shows the scripts, `e` asks for each package, and no installs nothing.

## kotodama recipe format

Each package is a directory in `flux-recipes/` containing a `kotodama` file. The format uses `[sections]` for declarative metadata and `%hooks` for shell execution blocks.

```
[meta]
name = hello
version = 2.12.1
description = "The classic Hello World program"
license = GPL-3.0
size = 1

[source]
url = https://ftp.gnu.org/gnu/hello/hello-2.12.1.tar.gz
sha256 = 8d99142afd92576f30b0cd7cb42a8dc6809998bc5d607d88761f512e26c7db20

[deps]
build = gcc make
runtime =
rebuild_on =

[build]
cflags = -O2 -pipe -march=x86-64-v2

%pre-build

%build
./configure --prefix=/usr
make

%post-build

%install
make DESTDIR=$DESTDIR install

%post-install
```

flux sets `$DESTDIR` before running `%install`. Recipes install into `$DESTDIR`, flux copies to the live system.

`%post-install` is a fifth, optional hook that runs only during `flux install`, never `flux build`, and operates directly on the real root filesystem instead of `$DESTDIR`. It exists for idempotent system-level mutations that can't be expressed as installed files, like creating a system user. Never write to `$DESTDIR` in this hook, absolute paths here mean the real system.

### Source types

`[source] url` accepts three forms: a direct tarball URL (`sha256` is its real checksum), a bare non-archive file such as a `.ttf` (copied into the build dir under its original name instead of extracted), or `git+<repo>#<ref>` (shallow-cloned; when `<ref>` is a floating branch rather than a tag, `sha256` is repurposed to hold a pinned commit hash instead of a tarball checksum).

### Rebuilding when a dependency moves

`rebuild_on` lists packages this one is compiled against, for the ones that break when their version changes (Qt's private API). flux records their versions at build time; when one differs, `flux check` lists the package, `flux upgrade` rebuilds it, and the binary cache key changes with it. List only packages that are also in `runtime`.

### Meta-packages

A recipe with an empty `[source]` is a meta-package: just a dependency list, optionally with a trivial `%install` (drop a few files) or `%post-install` (create a user). Meta-packages never touch the binary cache, local or remote. They re-run their hooks fresh on every build and install. Caching is only for real compiled artifacts from a fetched, checksummed source tree.

Meta-packages are also never gated by the "already installed" check that real packages get. Every `flux install <meta-pkg>` re-walks its full dependency list and re-runs its hooks, even if it was processed before. This is what lets a meta-package pick up new deps or hook changes on a later install without a version bump.

### `no_sysroot_stage`

During `flux build --cross`, every built package's `$DESTDIR` normally also gets copied into `cross_compile_sysroot` so later cross-built packages in the dependency chain can find it via `$FLUX_CROSS_SYSROOT`. A recipe that builds the cross toolchain itself (`gcc`, `binutils`) must not go through this: copying its own output back over the sysroot it was just built with corrupts that toolchain for every future cross build. Set `no_sysroot_stage = true` in `[meta]` to skip the copy for a recipe like that. Omit it (or set anything else) and the default, normal staging behavior applies.

### Hook environment

Every hook gets `DESTDIR` and `FLUX_RECIPE_DIR` (the recipe's own directory, useful for referencing `files/`). During `flux build --cross`, hooks also get `CC`, `CXX`, `AR`, `LD`, `STRIP`, `CPP`, `CROSS_COMPILE`, `FLUX_CROSS_HOST`, and `FLUX_CROSS_SYSROOT`, plus `PKG_CONFIG_PATH`/`PKG_CONFIG_LIBDIR`/`PKG_CONFIG_SYSROOT_DIR` pointed at the cross sysroot.

---

## Configuration

flux reads `/etc/flux/flux.conf` at startup:

```ini
local_repo_path = /var/lib/flux/recipes
remote_repo_url = https://github.com/shinigami-os/flux-recipes
binary_cache_url = https://cache.example.com
default_build_flags = -O2 -pipe -march=x86-64-v2
flux_pub_path = /etc/flux/flux.pub
flux_secret_key_path = /home/user/.minisign/flux.key
cross_compile_prefix = x86_64-linux-musl-
cross_compile_sysroot = /opt/musl-cross/x86_64-linux-musl
cross_toolchain_path = /opt/musl-cross/bin
cross_gcc_libpath = /opt/musl-cross/lib/gcc/x86_64-linux-musl/9.4.0
package_target = x86_64-linux-musl
alpine_mirror_url = https://dl-cdn.alpinelinux.org/alpine
alpine_branch = latest-stable
```

`alpine_mirror_url`/`alpine_branch` default to Alpine's own CDN and the `edge` branch if left unset. `latest-stable` (what Kira itself ships, in `kira-base`'s own `flux.conf`) is a real path on Alpine's CDN, not a placeholder - it always points at whatever Alpine's current stable release is, so it tracks forward on its own without ever needing to be bumped by hand. A specific version also works directly, e.g. `alpine_branch = v3.22`.

`flux check` always clones/syncs `flux-recipes`' GitHub default branch (`FLUX_RECIPES_REPO_URL`, compiled into `include/flux.h`) - there is no config option to pick a different one. Note `remote_repo_url` above is parsed but not currently used for anything.

`flux_secret_key_path` only needs to exist on a machine that publishes packages. If it's missing, `flux build`/`flux install` skip cache signing and storage instead of failing.

---

## Package database

Installed packages are tracked in `/var/lib/flux/installed/<pkg>/`:
- `info`: name, version, install date, auto/manual flag, source (`kotodama` or `alpine`)
- `files`: one absolute system path per line (empty for meta-packages)

`flux remove` reads the files list and deletes every installed file precisely. No orphaned files.

A package gets `auto_installed = 1` whenever it's pulled in purely as someone else's dependency. If it's later requested directly (`flux install <pkg>` on something already installed), its flag flips to `0` even without reinstalling anything. `flux autoremove` (and `flux remove -a`) only ever touch packages still flagged `1` that nothing else currently depends on.

---

## Building flux

```bash
make
sudo make install   # installs build/flux to /usr/bin/flux
```

Requires: `gcc`, `make`. No other dependencies.

Compiler flags: `-Wall -Wextra -pedantic -std=c11`

---

## Exit codes

| Code | Constant | Meaning |
|------|----------|---------|
| 0 | `FLUX_ERR_NONE` | Success |
| 1 | `FLUX_ERR_GENERAL` | General / unrecoverable error |
| 2 | `FLUX_ERR_USAGE` | Usage error (bad command, missing argument) |
| 3 | `FLUX_ERR_NOT_FOUND` | Package not found |
| 4 | `FLUX_ERR_DEPENDENCY` | Dependency resolution failure |
| 5 | `FLUX_ERR_BUILD` | Build failure |
| 6 | `FLUX_ERR_CACHE` | Cache error |
| 7 | `FLUX_ERR_NETWORK` | Network error |
| 8 | `FLUX_ERR_PERMISSION` | Permission error (needs root) |
| 9 | `FLUX_ERR_CONTAINER` | Reserved, currently unused |
| 10 | `FLUX_ERR_SOURCE` | Invalid or unavailable source |
| 11 | `FLUX_ERR_KOTODAMA` | Malformed recipe file |
| 130 | `FLUX_ERR_STOPPED` | Stopped by Ctrl-C |

Exit codes are stable. They will not be renumbered.

---

## Versioning

flux uses Kira's own release-based scheme, not semver: `YY.MM`, with an optional `-N` suffix for a hotfix release in that month (`26.06`, then `26.06-1` for the first hotfix). The version is a single compiled-in constant, `FLUX_VERSION` in `include/flux.h` - there's no separate VERSION file to drift out of sync with the binary.

Cutting a release is just `git tag <version> && git push --tags` on the `flux` repo - no GitHub Release object needed. `flux sys check` and `flux sys upgrade flux` read tags directly off the remote with `git ls-remote --tags`, pick the highest one with `sort -V`, and compare it against `FLUX_VERSION`. `flux sys check` just prints a notice if they differ; `flux sys upgrade flux` does the actual rebuild-and-swap.

## Package update reporting (`flux check` / `flux upgrade`)

`flux check` diffs the recipe repo's old and new `HEAD` after syncing (`git diff --name-only <old> <new> -- '*/kotodama'`) to find every recipe that changed. For each changed `<pkg>/kotodama`, if `pkg` is currently installed and its recorded version (`/var/lib/flux/installed/<pkg>/info`) differs from the version now in the recipe, it's reported as `pkg  old -> new`. Recipes that changed but aren't installed, or whose version didn't actually change (a comment tweak, a hook fix without a version bump), are not reported - this is meant to answer "what's outdated on my system," not "what changed upstream."

`flux check` also re-fetches and re-verifies both Alpine indexes (`main`/`community`) into `/var/cache/flux/alpine/`, then for every installed `source = alpine` package compares its recorded version against that freshly synced index the same way. This is also the only time the Alpine index is ever fetched over the network - `flux install`/`flux search` only ever read the cache `flux check` last wrote, so a first `flux install` of an Alpine package on a machine that has never run `flux check` fails with a "run 'flux check' first" error rather than silently fetching on its own.

`flux check` only reports (`--files` adds the locally modified files); `flux upgrade` installs exactly what it reported (`flux install -y`, one batch) - kotodama or Alpine alike - upgrading them to the version just synced.

An upgrade removes what the new version no longer ships, and older copies of its libraries left behind by earlier upgrades. A file another package records stays, nothing is followed through a symlinked folder, and a library stays unless the new version provides its soname: what was built from source against a dropped soname keeps starting.

Neither touches flatpak - `flux install --flatpak <pkg>` is the only flatpak-aware path, and updating an installed flatpak app is left to `flatpak update` directly.

## kira-base updates (`flux sys upgrade base`)

`kira-base` (musl, BusyBox, runit, eudev, the bootstrap `dhcpcd`/`curl`) isn't flux-managed and can't rebuild itself from source on an installed system the way flux can - it needs a cross-toolchain and kernel source tree. Instead, `flux sys check` reads `/etc/kira-release` and checks the `kira-base` repo's tags the same way it checks flux's own; if there's a newer one it just tells you to run `flux sys upgrade base`, it never runs automatically.

`flux sys upgrade base` fetches that release's `rootfs.tar.gz` and `initramfs.cpio.gz` from `binary_cache_url` (minisign-verified, same key as the package cache), then applies `/etc/kira-update-manifest` from inside the new rootfs - a list `kira-base`'s own Makefile generates, classifying every core file as:
- `live <path>`: safe to atomically replace right now (musl, BusyBox, curl, the CA bundle, the bootstrap `dhcpcd`) - nothing has it loaded as a continuously-running process, so new invocations just pick up the new file.
- `restart:<service> <path>`: replaced now, then that runit service is restarted (`eudev`, since unlike PID 1 it's a normal supervised service).
- `boot <path>`: replaced on disk now, but only takes effect on the next reboot (runit's own `runit-init`/`runsvdir`/`runsv` binaries and the `runit/1,2,3` stage scripts - they're continuously running already, replacing the file doesn't change what's executing in memory).

The new `/boot/initrd.img-<kernel>` is staged the same way, always reboot-required. `flux sys upgrade base` tells you at the end whether a reboot is needed.

Before anything is replaced, the installed version of every file in that list is copied to `/var/lib/flux/base-previous`, laid out like a release with a manifest of its own (plus `absent <path>` for what the new release adds). `flux sys rollback base` applies it, after saving the base it replaces the same way, so a second rollback undoes the first. When the new base does not boot at all, kira-base's initramfs (26.12-6 and later) copies the files back by itself with `kira.base=previous` on the kernel's command line, without running anything from the installed system; `kira-grub` adds a menu entry for it.

`flux sys upgrade` without a target does flux, then the kernel, then the base: the base only writes its initramfs for a kernel that is installed.

## What the desktop reads

- `/var/lib/flux/updates`: the packages the last `flux check` found (`name<TAB>version`), what `flux upgrade` installs.
- `/var/lib/flux/sys-updates`: what the last `flux sys check` run as root found (`flux|base|kernel<TAB>current<TAB>new`). Only written when everything could be reached.
- `/run/flux-restart`: what waits for a restart (`kernel`, `base`), gone after it.

Commands that change the system take a lock (`/run/flux.lock`): a second one waits for the first to finish.

## Kernel updates (`flux sys upgrade kernel`)

The Shinigami kernel is versioned as `<linux-version>-shinigami-<shinigami-version>` (e.g. `7.3.1-shinigami-26.11-1`), read straight off `uname -r`. `flux sys upgrade kernel` compares that against `{binary_cache_url}/kira-kernel/latest`, and if there's a newer one: downloads `kira-kernel-<version>.tar.gz` + its `.minisig` from the cache, verifies the signature, extracts it directly onto `/`, runs `depmod -a <version>` to regenerate module dependencies, and updates GRUB if `grub-mkconfig`/`update-grub` is present. The previous kernel's `/lib/modules/<version>` directory is left in place for rollback; `flux sys clean kernel` removes the old ones beyond the newest N (the running kernel is never a candidate). Right after an update, flux offers to run that clean-up (on a terminal only); `--clean` does it without asking, which leaves the running kernel plus the new one. Like the base update, this never runs automatically (`flux sys check` just notices a newer version is available and tells you to run it), and it always ends by reporting that a reboot is required.

## Status

`install`, `remove`, `autoremove`, `check`, `upgrade`, `why`, `list`, `build`, `version` and `sys` are fully working against both sources (kotodama and Alpine), including cross-compilation, mixed-source dependency resolution, a local + remote binary cache for kotodama builds, and a fully-implemented auto-installed/orphan tracking model.

Known gaps: `search`/`info` only see kotodama recipes, not the Alpine index.

See the [Kira Linux specification](https://github.com/shinigami-os) and the full project roadmap.

## License

GPL-2.0
