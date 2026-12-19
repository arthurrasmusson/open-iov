#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Build an out-of-tree Enterprise Linux 10 DKMS package
# (vgsp-dkms-<VERSION>-<RELEASE>.el10.noarch.rpm) and its source RPM from the
# working tree, using packaging/dkms/vgsp-dkms.spec.
#
# Needs rpmbuild: "dnf install rpm-build" on EL10/Fedora, or "apt install rpm".
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
VERSION="${1:-${VERSION:-1.0.6}}"
OUT_DIR="${2:-${REPO_ROOT}/dist}"

SPEC="${SCRIPT_DIR}/vgsp-dkms.spec"
TARNAME="open-iov-${VERSION}"

if ! command -v rpmbuild >/dev/null 2>&1; then
    echo "rpmbuild not found: install rpm-build (EL/Fedora) or rpm (Debian/Ubuntu)" >&2
    exit 1
fi

TOPDIR="$(mktemp -d)"
trap 'rm -rf "${TOPDIR}"' EXIT
mkdir -p "${TOPDIR}/SOURCES" "${TOPDIR}/SPECS" "${OUT_DIR}"

# Source tarball with the same top-level layout as the GitHub release archive
# (open-iov-<VERSION>/...), holding only the files the spec installs.
STAGE="${TOPDIR}/${TARNAME}"
mkdir -p "${STAGE}/kernel/include" "${STAGE}/kernel/architecture" "${STAGE}/kernel/version"
cp -p "${REPO_ROOT}/LICENSE" "${STAGE}/"
cp -p "${REPO_ROOT}/kernel/Makefile" "${REPO_ROOT}/kernel/Kconfig" \
    "${REPO_ROOT}/kernel/dkms.conf" "${STAGE}/kernel/"
cp -p "${REPO_ROOT}/kernel/"*.c "${REPO_ROOT}/kernel/"*.h "${STAGE}/kernel/"
rm -f "${STAGE}/kernel/"*.mod.c "${STAGE}/kernel/golden-mme-"*.h
cp -p "${REPO_ROOT}/kernel/include/"*.h "${STAGE}/kernel/include/"
cp -p "${REPO_ROOT}/kernel/architecture/"*.c "${REPO_ROOT}/kernel/architecture/"*.h \
    "${STAGE}/kernel/architecture/"
cp -p "${REPO_ROOT}/kernel/version/"*.c "${REPO_ROOT}/kernel/version/"*.h \
    "${STAGE}/kernel/version/"
tar -C "${TOPDIR}" --owner=0 --group=0 --numeric-owner \
    -czf "${TOPDIR}/SOURCES/${TARNAME}.tar.gz" "${TARNAME}"

# Stamp the requested version into a copy of the spec.
sed -e "s/^\(Version:[[:space:]]*\).*/\1${VERSION}/" "${SPEC}" > "${TOPDIR}/SPECS/vgsp-dkms.spec"

# Hosts without an RPM %dist (e.g. Ubuntu) label the package for its EL10
# target and use EL's unversioned doc/license directories.
RPMBUILD_ARGS=(--define "_topdir ${TOPDIR}")
if [ -z "$(rpm --eval '%{?dist}' 2>/dev/null)" ]; then
    RPMBUILD_ARGS+=(--define "dist .el10" --define '_docdir_fmt %%{NAME}')
fi

rpmbuild -ba "${RPMBUILD_ARGS[@]}" "${TOPDIR}/SPECS/vgsp-dkms.spec"

for f in "${TOPDIR}/RPMS/noarch/"*.rpm "${TOPDIR}/SRPMS/"*.src.rpm; do
    name="$(basename "${f}")"
    cp -p "${f}" "${OUT_DIR}/${name}"
    (cd "${OUT_DIR}" && sha256sum "${name}" > "${name}.sha256")
    echo "Built: ${OUT_DIR}/${name}"
    cat "${OUT_DIR}/${name}.sha256"
done
