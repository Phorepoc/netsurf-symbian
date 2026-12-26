#!/usr/bin/env bash
# Copyright The Phorepoc Authors
# SPDX-License-Identifier: GPL-2.0-only
#
# sis.sh -- the pdk's package.yml runs it after the components: the engine plug-in as
# $PHOREPOC_BUILD/sis/netsurf-symbian-<arch>.sis (the DLL, its ECom registration, the resources and the CA bundle), and on ARM
# netsurf-symbian-legacy-arm.sis, the same for older Symbian phones with mbedTLS. Both have one package UID: one replaces the other.
set -eu
ARCH=${PHOREPOC_ARCH:-x32}
# Link stubs: a name the DLL calls that no provider exports is linked to a stub that panics the caller (EUSRNIMP). The
# emitter records them in <image>.linkstubs; the release fails on any name recipes/linkstubs.allow does not list
# ("name  # reason" lines). A silent stub cost us SVG (libdom's XML binding was left out of the build).
case "$ARCH" in arm) STUBS=$PHOREPOC_BUILD/arm/img ;; arm64|x64) STUBS=$PHOREPOC_BUILD/${ARCH}img ;; *) STUBS=$PHOREPOC_BUILD/x32img ;; esac
ALLOW=$(dirname "$0")/linkstubs.allow
check_stubs() {   # <image>
  local f=$STUBS/$1.linkstubs bad
  [ -f "$f" ] || { echo "sis.sh: no $f (the emitter's link-stub record)"; exit 1; }
  bad=$(grep -v '^$' "$f" | while read -r n; do grep -qE "^$n([[:space:]]|$)" "$ALLOW" 2>/dev/null || echo "$n"; done)
  [ -z "$bad" ] || { echo "sis.sh: $f has link stubs not in recipes/linkstubs.allow:"; echo "$bad"; exit 1; }
}
# The SIS carries its release's version (PHOREPOC_PACKAGE_VERSION, set by the pdk's package.yml), so a newer release is an
# upgrade. It installs through the Catalogue; no image carries an engine.
# The licences of everything in the DLL (GPL-2.0 for NetSurf, the libraries' own, MPL-2.0 for the CA bundle), NOTICE and the
# written source offer go with it, to \resource\phweb\netsurf\licences\.
REPO=$(cd "$(dirname "$0")/.." && pwd)
package() {   # <component> <image> <file name> <name> <TLS library's licence file to leave out> [make_sis.py options]
  local key=$1 img=$2 out=$3 name=$4 skip=$5 lic= f; shift 5
  check_stubs "$img"
  for f in "$REPO"/LICENSES/* "$REPO/LICENSE" "$REPO/NOTICE" "$REPO/SOURCE-OFFER.txt"; do
    [ "$(basename "$f")" = "$skip" ] || lic="$lic --file $f=!:/resource/phweb/netsurf/licences/$(basename "$f")"
  done
  python3 "$PHOREPOC_PDK/tools/make_sis.py" "$key" "$@" --unsigned --version "${PHOREPOC_PACKAGE_VERSION:-1.0.0}" \
    --name "$name" --vendor Phorepoc $lic --out "$PHOREPOC_BUILD/sis/$out"
}
if [ "$ARCH" = arm ]; then
  package phewebengine_netsurf_arm phewebengine_netsurf.dll netsurf-symbian-arm.sis "NetSurf web engine" mbedTLS-Apache-2.0.txt --arm
  package phewebengine_netsurf_legacy phewebengine_netsurf_legacy.dll netsurf-symbian-legacy-arm.sis "NetSurf web engine" OpenSSL-Apache-2.0.txt --arm
else   # (arm64/x64: the x32 component, make_sis.py takes PHOREPOC_ARCH)
  package phewebengine_netsurf phewebengine_netsurf.dll "netsurf-symbian-$ARCH.sis" "NetSurf web engine" mbedTLS-Apache-2.0.txt
fi
