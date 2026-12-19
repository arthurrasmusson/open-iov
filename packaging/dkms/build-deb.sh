#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Build an out-of-tree Debian/Ubuntu DKMS package (vgsp-dkms_<VERSION>_all.deb).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
VERSION="${1:-${VERSION:-1.0.6}}"
OUT_DIR="${2:-${REPO_ROOT}/dist}"

PKG_NAME="vgsp-dkms"
MOD_NAME="vgsp"
STAGE="$(mktemp -d)"
trap 'rm -rf "${STAGE}"' EXIT

SRC_DEST="${STAGE}/usr/src/${MOD_NAME}-${VERSION}"
DOC_DEST="${STAGE}/usr/share/doc/${PKG_NAME}"
DEB_DIR="${STAGE}/DEBIAN"

mkdir -p "${SRC_DEST}/include" "${SRC_DEST}/architecture" "${SRC_DEST}/version" \
	 "${DOC_DEST}" "${DEB_DIR}" "${OUT_DIR}"

# Copy clean kernel module sources only (no build artifacts, local-only headers, or unit test modules)
cp -a "${REPO_ROOT}/kernel/Makefile" "${REPO_ROOT}/kernel/Kconfig" "${SRC_DEST}/"
cp -a "${REPO_ROOT}/kernel/"*.c "${REPO_ROOT}/kernel/"*.h "${SRC_DEST}/"
rm -f "${SRC_DEST}/"*.mod.c "${SRC_DEST}/golden-mme-"*.h
cp -a "${REPO_ROOT}/kernel/include/"*.h "${SRC_DEST}/include/"
cp -a "${REPO_ROOT}/kernel/architecture/"*.c "${REPO_ROOT}/kernel/architecture/"*.h \
	"${SRC_DEST}/architecture/"
cp -a "${REPO_ROOT}/kernel/version/"*.c "${REPO_ROOT}/kernel/version/"*.h \
	"${SRC_DEST}/version/"

# Generate version-stamped dkms.conf
sed "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"${VERSION}\"/" \
	"${REPO_ROOT}/kernel/dkms.conf" > "${SRC_DEST}/dkms.conf"

# Documentation & copyright
cat <<'EOF' > "${DOC_DEST}/copyright"
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: open-iov
Upstream-Contact: Arthur Hanson Rasmusson <arthur@vgpu.io>
Source: https://github.com/arthurrasmusson/open-iov

Files: *
Copyright: 2026 Open-IOV contributors
License: GPL-2.0
 On Debian systems, the complete text of the GNU General Public License
 version 2 can be found in `/usr/share/common-licenses/GPL-2'.

Files: include/nv-vgpu-vfio-interface.h
Copyright: 2016-2025 NVIDIA CORPORATION & AFFILIATES
License: MIT
 Permission is hereby granted, free of charge, to any person obtaining a copy
 of this software and associated documentation files (the "Software"), to deal
 in the Software without restriction, including without limitation the rights
 to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:
 .
 The above copyright notice and this permission notice shall be included in all
 copies or substantial portions of the Software.
EOF

cat <<EOF > "${DOC_DEST}/README.Debian"
Open-IOV vGSP DKMS Kernel Module (vgsp ${VERSION})
==================================================

This package installs the out-of-tree Open-IOV vGSP VFIO mediated device
kernel module sources into /usr/src/vgsp-${VERSION}/ and builds vgsp.ko
(release build, VGSP_DEBUG=0) automatically via DKMS for every installed
kernel with headers.

Check DKMS status:
  dkms status vgsp

Load the module manually (example; see https://open-iov.org for GPU-specific
firmware and operational flags):
  sudo modprobe vgsp

Optional experimental host video output (dual-gated, OFF by default):
  To opt in, add VGSP_EXP_HOST_VIDEO=1 to MAKE[0] in /usr/src/vgsp-${VERSION}/dkms.conf,
  rebuild via "sudo dkms install --force vgsp/${VERSION}", and load with
  vgsp_exp_host_video=1. See docs/10-post-1.0/host-video-output-design.md.

Project documentation:
  https://github.com/arthurrasmusson/open-iov
  https://open-iov.org
EOF

INSTALLED_SIZE="$(du -sk "${STAGE}/usr" | awk '{print $1}')"

cat <<EOF > "${DEB_DIR}/control"
Package: ${PKG_NAME}
Version: ${VERSION}
Section: kernel
Priority: optional
Architecture: all
Installed-Size: ${INSTALLED_SIZE}
Depends: dkms (>= 2.1.0.0), build-essential
Recommends: linux-headers-generic | linux-headers-nvidia | linux-headers-amd64 | linux-headers-arm64
Maintainer: Arthur Hanson Rasmusson <arthur@vgpu.io>
Homepage: https://open-iov.org
Description: Open-IOV vGSP VFIO mediated vGPU kernel module (DKMS)
 Out-of-tree DKMS source package for vgsp.ko, the Open-IOV virtual GPU
 System Processor (vGSP) host VFIO mediated device driver for GSP-capable
 NVIDIA GPUs. Enables unmodified Linux and Windows guest drivers over
 KVM/QEMU with per-tenant VRAM isolation and physical silicon execution.
EOF

cat <<EOF > "${DEB_DIR}/postinst"
#!/bin/sh
set -e

NAME="${MOD_NAME}"
VERSION="${VERSION}"

case "\$1" in
	configure)
		if [ -x /usr/lib/dkms/common.postinst ]; then
			/usr/lib/dkms/common.postinst "\${NAME}" "\${VERSION}" "" "" "\$2"
		else
			dkms add -m "\${NAME}" -v "\${VERSION}" || true
			dkms build -m "\${NAME}" -v "\${VERSION}"
			dkms install -m "\${NAME}" -v "\${VERSION}"
		fi
		;;
esac

exit 0
EOF

cat <<EOF > "${DEB_DIR}/prerm"
#!/bin/sh
set -e

NAME="${MOD_NAME}"
VERSION="${VERSION}"

case "\$1" in
	remove|upgrade|deconfigure)
		if command -v dkms >/dev/null 2>&1; then
			dkms remove -m "\${NAME}" -v "\${VERSION}" --all || true
		fi
		;;
esac

exit 0
EOF

chmod 0755 "${STAGE}"
find "${STAGE}/usr" -type d -exec chmod 0755 {} +
find "${STAGE}/usr" -type f -exec chmod 0644 {} +
chmod 0755 "${DEB_DIR}" "${DEB_DIR}/postinst" "${DEB_DIR}/prerm"
chmod 0644 "${DEB_DIR}/control"

DEB_PATH="${OUT_DIR}/${PKG_NAME}_${VERSION}_all.deb"
dpkg-deb --root-owner-group --build "${STAGE}" "${DEB_PATH}"
(cd "${OUT_DIR}" && sha256sum "$(basename "${DEB_PATH}")" > "$(basename "${DEB_PATH}").sha256")
echo "Built: ${DEB_PATH}"
cat "${DEB_PATH}.sha256"
