# Homebrew

`slosh.rb` is a **formula**, which is the right kind of thing. The distinction,
since it is the first question anyone asks:

| | what it is for | what it does |
|---|---|---|
| **formula** | command-line software | brew builds it (or fetches a prebuilt "bottle") into `Cellar/` and symlinks `bin/` |
| **cask** | prebuilt macOS apps: `.app`, `.dmg`, `.pkg` | brew unpacks the drop into `/Applications`, builds nothing |

slosh is a binary you run in a terminal and it builds from source in under a
minute, so: formula. A cask would be the answer only if we shipped the signed,
notarized zip that `Makefile.macos` produces and wanted brew to just drop it in
place.

## The tap

A formula has to live in a *tap* — a git repo named `homebrew-<tapname>` full
of `Formula/*.rb`. Ours is `homebrew-slosh`, so users say:

```bash
brew tap sl0p-foo/slosh
brew install slosh
```

The tap lives at `github.com/sl0p-foo/homebrew-slosh`, which brew resolves
from the short name on its own. `brew install --HEAD slosh` builds the tip of
master instead of the pinned release.

Homebrew asks before it loads formulae from a third-party tap ("tap trust").
Interactively that is a y/n prompt on the first install; a non-interactive
install refuses instead, so scripts and install docs should trust the formula
first:

```bash
brew trust --formula sl0p-foo/slosh/slosh
```

(Getting into `homebrew-core` — plain `brew install slosh`, no tap — has a
higher bar: a stable tagged release, a LICENSE, notable usage, and no
network access during the build. See "known rough edges" below.)

## Source, and a bottle on Apple Silicon

The formula builds from source, and on Apple Silicon a release also carries
a **bottle**: Homebrew's own binary format, a tarball of the installed keg,
listed in the formula's `bottle do` block. Where a bottle matches, brew pours
it and never runs the build. That matters for two reasons, and neither is
notarization (brew does not quarantine what it downloads):

- **The build is not "one thing".** The formula needs zig, and Homebrew's zig
  brings llvm with it: a compiler stack to build one static binary.
- **Any source build is gated on current Command Line Tools.** Brew runs its
  build-from-source checks before *any* formula without a matching bottle,
  even one whose install compiles nothing, and refuses outright when the CLT
  are a release behind -- which is most macs, most of the time. A poured
  bottle skips those checks (`FormulaInstaller#install`: `unless pour_bottle?`).

The bottle is not built with `brew bottle` on a mac. `contrib/brew-bottle`
assembles it on the release box from the release's **signed, notarized zip**
(the binary, byte for byte) and `git archive` of the tag (config, themes,
docs), in the layout the formula's install produces, reproducibly. It is
attached to the GitHub release and pinned by `brew-release` with `cellar:
:any_skip_relocation`, so brew rewrites nothing in the keg and the binary
keeps its Developer ID signature.

**One bottle covers every macOS from its tag on.** Brew pours a bottle built
for an older macOS on a newer one of the same arch (`find_older_compatible_tag`
in `extend/os/mac/utils/bottles.rb`), so the single tag is the binary's
minos: `arm64_ventura` for the macOS-13 build covers Ventura through Tahoe and
beyond. That is why the old objection -- "bottles need a builder per macOS
version" -- does not apply to a static binary with a pinned minimum
(`MACOS_MIN` in `Makefile.macos`). A minos that is not a major release (the
26.4.1 that v0.1.5-v0.1.9 were accidentally built with) has no honest tag;
those releases have no bottle and build from source.

Everyone else -- Linux, Intel macs, a macOS older than the tag, `--HEAD` --
builds from source as before.

## Releasing

`slosh.rb` here is the source of truth; the tap repo gets a copy.

**This needs no mac and no brew.** `brew-release` resolves a ref, downloads the
snapshot and hashes it, and for a tag fetches the release's macOS zip (to read
the binary's minos) and its bottle, so cutting a release works from the Linux
box — which is the point, because that is where releases are cut.
`contrib/ship` builds the bottle (`contrib/brew-bottle`) and attaches it to the
GitHub release before it runs `brew-release`.

```bash
git fetch origin && git push origin v0.2.0             # brew-release pins what
                                                       # the server can serve
contrib/brew-release --tap ../homebrew-slosh          # pin origin/master
contrib/brew-release --tap ../homebrew-slosh v0.2.0   # pin a pushed tag
```

Then, on a machine that has brew (either OS), prove it before pushing the tap:

```bash
brew install --build-from-source contrib/homebrew/slosh.rb
brew test slosh
```

The script resolves the ref to a full commit id, downloads the cgit snapshot,
hashes it, and rewrites `url` / `version` / `sha256`. Untagged pins are
versioned `0.1.0-<commits>-<short>` so brew can tell which build is newer;
a tag is used verbatim.

Before pushing a formula change:

```bash
brew style sl0p/slosh
brew audit --strict --tap=sl0p/slosh
```

## Known rough edges

- **The build fetches.** `zig build` downloads the pinned libghostty-vt
  dependencies from `deps.files.ghostty.org` during `make vendor`. Homebrew's
  sandbox allows this (verified), but homebrew-core forbids it — that would
  need the zig packages vendored into the tarball or declared as `resource`s.
- **Snapshot tarballs.** GitHub generates `/archive/<sha>.tar.gz` on demand;
  the bytes are stable per ref (and after the Jan 2023 compression incident
  GitHub committed to keeping them so), which is what the `sha256` relies on.
  If that ever changes, switch the formula to
  `url "https://github.com/sl0p-foo/slosh.git", using: :git, revision: "<sha>"`,
  which is content-addressed and needs no hash.
