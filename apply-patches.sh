#!/bin/bash
# apply-patches.sh AOSP : apply HeroNougat's patches to an android-7.1.2_r39 tree (repo sync'd), one `git am` series
# per project (patches/<project path>/NNNN-*.patch), and link vendor/hero into it. Safe to rerun: a project whose
# patches are already applied is skipped.
set -eu
HN=$(cd "$(dirname "$0")" && pwd); AOSP=$(readlink -f "${1:?usage: apply-patches.sh AOSP_TREE}")
for d in $(cd "$HN/patches" && find . -name '0001-*.patch' -printf '%h\n' | sed 's|^\./||' | sort); do
  M=$AOSP/.heronougat-applied/$(echo "$d" | tr / _)
  [ -e "$M" ] && { echo "already applied: $d"; continue; }
  git -C "$AOSP/$d" -c user.name=heronougat -c user.email=heronougat@localhost am -q --keep-cr "$HN/patches/$d"/*.patch
  mkdir -p "$AOSP/.heronougat-applied"; touch "$M"
  echo "applied: $d ($(ls "$HN/patches/$d" | wc -l) patches)"
done
[ -e "$AOSP/vendor/hero" ] || { mkdir -p "$AOSP/vendor"; ln -s "$HN/vendor/hero" "$AOSP/vendor/hero"; echo "linked vendor/hero"; }
