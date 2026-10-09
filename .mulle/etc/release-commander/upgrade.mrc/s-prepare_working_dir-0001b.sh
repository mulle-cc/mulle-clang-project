#!/bin/bash
# Prepare the working directory for an upgrade.
#
# Requires:
#   MULLE_CLANG_DIR  current outer directory (e.g. /src/srcL/mulle-clang-22.1.8)
#   NEW_VERSION      new mulle-clang version, e.g. 23.1.3
#   MODE             copy | inplace
#
# Optional:
#   MULLE_FLAG_FORCE=YES   copy even if free space looks insufficient
#
# On MODE=copy, creates "<parent>/mulle-clang-<NEW_VERSION>" via cp -a.
# Always prints the resulting "MULLE_CLANG_DIR=<dir>" on success.
set -e

: "${MULLE_CLANG_DIR:?set MULLE_CLANG_DIR}"
: "${NEW_VERSION:?set NEW_VERSION e.g. 23.1.3}"
: "${MODE:?set MODE=copy or MODE=inplace}"

SRC="$(cd "${MULLE_CLANG_DIR}" && pwd)"
PARENT="$(dirname "${SRC}")"
DST="${PARENT}/mulle-clang-${NEW_VERSION}"

if [ "${MODE}" = "inplace" ]; then
   echo "Working in-place: ${SRC}"
   echo "MULLE_CLANG_DIR=${SRC}"
   exit 0
fi

if [ "${MODE}" != "copy" ]; then
   echo "MODE must be 'copy' or 'inplace' (got '${MODE}')" >&2
   exit 1
fi

if [ "${SRC}" = "${DST}" ]; then
   echo "Source and target are the same: ${SRC}" >&2
   exit 1
fi

if [ -e "${DST}" ]; then
   echo "Target directory already exists: ${DST}" >&2
   exit 1
fi

#
# Free-space pre-check: refuse to copy when there is clearly not enough room.
# This protects constrained hosts / CI runners from filling their disk.
#
if [ "${MULLE_FLAG_FORCE:-}" != "YES" ] && command -v du >/dev/null 2>&1; then
   needed_kb="$(du -sk "${SRC}" 2>/dev/null | cut -f1 || echo 0)"
   free_kb="$(df -Pk "${PARENT}" 2>/dev/null | awk 'NR==2 {print $4}' || echo 0)"
   if [ -n "${needed_kb}" ] && [ "${needed_kb}" -gt 0 ] && [ -n "${free_kb}" ]; then
      required_kb=$(( needed_kb + needed_kb / 10 ))   # +10% headroom
      if [ "${free_kb}" -lt "${required_kb}" ]; then
         echo "Not enough free space to copy:" >&2
         echo "  need ~$(( needed_kb / 1024 / 1024 ))G, free ~$(( free_kb / 1024 / 1024 ))G on ${PARENT}" >&2
         echo "  Use MODE=inplace (recommended on space-constrained hosts/CI)," >&2
         echo "  or set MULLE_FLAG_FORCE=YES to copy anyway." >&2
         exit 2
      fi
   fi
fi

echo "Copying ${SRC} -> ${DST} (several GB, please wait)..."
cp -a "${SRC}" "${DST}"

echo "Copied ${SRC} -> ${DST}"
echo "MULLE_CLANG_DIR=${DST}"
