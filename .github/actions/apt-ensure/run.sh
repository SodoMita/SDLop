#!/usr/bin/env bash
# Install the given apt packages, but only if one is actually missing.
#
# Why this exists: ubuntu-24.04 already carries nearly everything this
# pipeline installs, so the honest common case is "nothing to do". apt-get
# update, which every job used to run unconditionally, was measured at 7-28 s
# per job and 138 s on one run against a slow mirror (run 48189742881: 151 s
# of the ASan row's 155 s "Install dependencies", with the install itself at
# 2 s). Skipping it when there is nothing to install is the whole point.
#
# Usable two ways, because some callers are inside a matrix `case` where an
# action is awkward:
#
#   .github/actions/apt-ensure/run.sh "cmake ninja-build pkgconf"
#   .github/actions/apt-ensure/run.sh "wine64 xvfb" "-o Acquire::Retries=2"
#
# Second argument replaces the default install flags.
set -uo pipefail

PACKAGES="${1:-}"
APT_ARGS="${2:---no-install-recommends}"

if [ -z "$PACKAGES" ]; then
  echo "usage: run.sh \"pkg1 pkg2 ...\" [extra apt-get install args]" >&2
  exit 2
fi

missing=""
total=0
for p in $PACKAGES; do
  total=$((total + 1))
  # dpkg-query rather than dpkg -s: the latter prints an error for an unknown
  # package and its exit status is not a reliable "is it installed".
  if ! dpkg-query -W -f='${Status}' "$p" 2>/dev/null \
       | grep -q '^install ok installed$'; then
    missing="$missing $p"
  fi
done

summary() {
  [ -n "${GITHUB_STEP_SUMMARY:-}" ] || return 0
  printf '%s\n' "$@" >> "$GITHUB_STEP_SUMMARY" 2>/dev/null || true
}

if [ -z "$missing" ]; then
  echo "apt: all $total packages already installed - apt-get not run"
  summary "### apt: skipped" \
          "All $total requested packages were already present on the runner image."
  exit 0
fi

echo "apt: missing ->$missing"
{
  echo "### apt: installing"
  echo '```'
  echo "$missing" | tr ' ' '\n' | sed '/^$/d'
  echo '```'
} > /tmp/apt-summary.$$ 2>/dev/null || true
[ -s /tmp/apt-summary.$$ ] && summary "$(cat /tmp/apt-summary.$$)"
rm -f /tmp/apt-summary.$$

# Only reached when something is genuinely absent: a stale package list is
# only worth refreshing if we are about to install from it.
#
# No Translation-en and no by-hash: the runner image already carries the lists
# it shipped with, and installing by exact version needs neither. Measured on
# linux Debug in run 48333848942, this step was 33 s of which 15 s was
# `apt-get update` pulling 14.4 MB - the .deb files themselves came from the
# cache in the next command.
sudo apt-get update \
  -o Acquire::Languages=none \
  -o Acquire::IndexTargets::deb::Contents-deb::DefaultEnabled=false

# Where the .deb files live. This directory is world-writable so that the
# toolchain cache (see ci.yml) can carry them across runs from a plain tar
# restore - the whole reason the old /var/cache/apt cache never worked is that
# tar runs as `runner` and /var/cache/apt is root's.
DEB_DIR="${SDLOP_DEB_DIR:-}"
# Create it: on a cache miss actions/cache does not leave the directory behind,
# and the first version of this bailed out on `-d` being false - so the run
# downloaded 253 MB, never pointed apt anywhere, kept zero .deb files and
# saved a 4 MB cache of nothing. The cache held only lock/partial, which is
# exactly what a 4 MB archive of this directory looks like.
if [ -n "$DEB_DIR" ]; then
  mkdir -p "$DEB_DIR" 2>/dev/null || true
fi
if [ -n "$DEB_DIR" ] && [ -d "$DEB_DIR" ]; then
  # A --print-uris pass costs a second and turns "download 253 MB from the
  # mirror" into "download what the cache does not already have".
  want="$(mktemp)"
  # shellcheck disable=SC2086
  apt-get install -y $APT_ARGS --print-uris --reinstall $missing 2>/dev/null \
    | sed -n "s/^'\(.*\.deb\)'.*/\1/p" > "$want" || true
  have=0
  total=0
  while IFS= read -r url; do
    [ -n "$url" ] || continue
    total=$((total + 1))
    base="${url##*/}"
    if [ -f "$DEB_DIR/$base" ]; then
      have=$((have + 1))
    fi
  done < "$want"
  echo "apt: $have of $total .deb files already in the toolchain cache"
  rm -f "$want"
  if [ "$have" -gt 0 ]; then
    # Point apt at the local files first. An index over the directory is what
    # lets apt resolve a dependency on a package name rather than a bare path.
    ( cd "$DEB_DIR" && dpkg-scanpackages . /dev/null 2>/dev/null \
        | gzip -9c > Packages.gz ) || true
    if [ -s "$DEB_DIR/Packages.gz" ]; then
      echo "deb [trusted=yes] file://$DEB_DIR ./" | sudo tee /etc/apt/sources.list.d/sdlop-cache.list >/dev/null
      sudo apt-get update -o Dir::Etc::sourcelist=/etc/apt/sources.list.d/sdlop-cache.list \
        -o Dir::Etc::sourceparts=- -o APT::Get::List-Cleanup=0 >/dev/null 2>&1 || true
    fi
  fi
fi

# Keep the downloads for the next run's cache. Two things decide this:
#   * this image sets Binary::apt::APT::Keep-Downloaded-Packages "0", so apt
#     deletes each .deb the moment it is installed - pointing apt at the cache
#     directory is what keeps them (a post-install `cp` out of /var/cache/apt
#     finds nothing, which is what the first version of this did);
#   * apt refuses to write into a directory it considers insecure unless the
#     config says so, and the cache directory has to stay world-writable or the
#     `runner`-owned cache step cannot archive it.
if [ -n "$DEB_DIR" ] && [ -d "$DEB_DIR" ]; then
  # shellcheck disable=SC2086
  sudo -E apt-get install -y $APT_ARGS \
    -o Dir::Cache::archives="$DEB_DIR" \
    -o APT::Sandbox::User=root \
    $missing
  sudo chown -R "$(id -u):$(id -g)" "$DEB_DIR" 2>/dev/null || true
  saved="$(find "$DEB_DIR" -maxdepth 1 -name '*.deb' 2>/dev/null | wc -l)"
  echo "apt: kept $saved .deb files for the toolchain cache ($(du -sh "$DEB_DIR" 2>/dev/null | cut -f1))"
else
  # shellcheck disable=SC2086
  sudo -E apt-get install -y $APT_ARGS $missing
fi
