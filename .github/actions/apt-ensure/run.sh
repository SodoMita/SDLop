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
sudo apt-get update
# shellcheck disable=SC2086
sudo -E apt-get install -y $APT_ARGS $missing
