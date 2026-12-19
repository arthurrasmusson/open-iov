# SPDX-License-Identifier: BSD-3-Clause
#
# Out-of-tree DKMS RPM for vgsp.ko on Enterprise Linux 10 (RHEL 10,
# AlmaLinux 10, Rocky Linux 10, CentOS Stream 10, Oracle Linux 10).
# DKMS comes from EPEL 10.
#
# From a release tag:   spectool -g -R vgsp-dkms.spec && rpmbuild -ba vgsp-dkms.spec
# From a working tree:  make dkms-rpm VERSION=<version>   (packaging/dkms/build-rpm.sh)

%global dkms_name       vgsp
%global upstream_url    https://github.com/arthurrasmusson/open-iov
%{!?_modprobedir:%global _modprobedir %{_prefix}/lib/modprobe.d}

Name:           vgsp-dkms
Version:        1.0.6
Release:        1%{?dist}
Summary:        Open-IOV vGSP VFIO mediated virtual GPU kernel module (DKMS)

# kernel/** is GPL-2.0 (see LICENSE); include/nv-vgpu-vfio-interface.h is MIT.
License:        GPL-2.0-only AND MIT
URL:            https://open-iov.org
Source0:        %{upstream_url}/archive/%{version}/open-iov-%{version}.tar.gz

BuildArch:      noarch

# BUILD_EXCLUSIVE_KERNEL_MIN in dkms.conf needs dkms >= 3.0.11. On EL10, dkms
# itself pulls in gcc, make and kernel-devel-matched for the installed kernels.
Requires:       dkms >= 3.0.11

%description
Out-of-tree DKMS source package for the vgsp kernel module, the Open-IOV
virtual GPU System Processor (vGSP) host VFIO mediated device driver for
GSP-capable NVIDIA GPUs. Enables unmodified Linux and Windows guest drivers
over KVM/QEMU with per-tenant VRAM isolation and physical silicon execution.

DKMS builds a release module (VGSP_DEBUG=0) for the running kernel and
rebuilds it on kernel updates. The module is not loaded automatically; see
README.vgsp-dkms.

%prep
%autosetup -n open-iov-%{version}

%build
cat > README.vgsp-dkms <<'EOF'
Open-IOV vGSP DKMS Kernel Module (vgsp %{version})
==================================================

This package installs the out-of-tree Open-IOV vGSP VFIO mediated device
kernel module sources into %{_usrsrc}/%{dkms_name}-%{version}/ and builds
vgsp.ko (release build, VGSP_DEBUG=0) via DKMS. DKMS rebuilds the module
when new kernels are installed (kernel-install plugin) and at boot
(dkms.service).

Check DKMS status:
  dkms status vgsp

Build for a kernel other than the running one:
  sudo dkms install -m %{dkms_name} -v %{version} -k <kernel-version>

Secure Boot:
  DKMS signs the module with its own key. Enroll the key once, then reboot
  and complete the enrollment in the MOK manager:
    sudo mokutil --import /var/lib/dkms/mok.pub

Loading:
  vgsp.ko is blacklisted for automatic loading by
  %{_modprobedir}/vgsp-dkms.conf: it declares PCI aliases for the GPUs it
  drives, so udev and DKMS would otherwise load it with default parameters,
  and a later "modprobe vgsp gsp_phys_gpu=1 ..." would then do nothing.
  Explicit loads still work, for example:
    sudo modprobe vgsp
  See https://open-iov.org for GPU-specific firmware and operational flags.
  To allow automatic loading, create an empty /etc/modprobe.d/vgsp-dkms.conf.

Project documentation:
  %{upstream_url}
  https://open-iov.org
EOF

%install
dest=%{buildroot}%{_usrsrc}/%{dkms_name}-%{version}
install -d "${dest}/include" "${dest}/architecture" "${dest}/version"

# Clean kernel module sources only (no build artifacts or unit test modules).
install -pm 0644 kernel/Makefile kernel/Kconfig kernel/*.c kernel/*.h "${dest}/"
rm -f "${dest}"/*.mod.c "${dest}/golden-mme-"*.h
install -pm 0644 kernel/include/*.h "${dest}/include/"
install -pm 0644 kernel/architecture/*.c kernel/architecture/*.h "${dest}/architecture/"
install -pm 0644 kernel/version/*.c kernel/version/*.h "${dest}/version/"

# Version-stamped dkms.conf.
sed -e 's/^PACKAGE_VERSION=.*/PACKAGE_VERSION="%{version}"/' kernel/dkms.conf > "${dest}/dkms.conf"
chmod 0644 "${dest}/dkms.conf"

install -d %{buildroot}%{_modprobedir}
cat > %{buildroot}%{_modprobedir}/vgsp-dkms.conf <<'EOF'
# Installed by vgsp-dkms. vgsp.ko declares PCI aliases for the GPUs it drives,
# so udev and DKMS (modprobe_on_install) would otherwise load it automatically
# with default parameters. Load it explicitly instead (modprobe/insmod or
# scripts/stack_manager.sh). To allow automatic loading, create an empty
# /etc/modprobe.d/vgsp-dkms.conf to override this file.
blacklist vgsp
EOF
chmod 0644 %{buildroot}%{_modprobedir}/vgsp-dkms.conf

%check
dest=%{buildroot}%{_usrsrc}/%{dkms_name}-%{version}
grep -qx 'PACKAGE_VERSION="%{version}"' "${dest}/dkms.conf"
# Every object kbuild links into vgsp.ko must have its source staged.
objs=$(sed -n '/^vgsp-y/,/^$/p' "${dest}/Makefile" | grep -o '[[:alnum:]_/]*\.o')
test -n "${objs}"
for obj in ${objs}; do
    test -f "${dest}/${obj%%.o}.c" || { echo "missing source for ${obj}" >&2; exit 1; }
done

%post
dkms add -m %{dkms_name} -v %{version} -q --rpm_safe_upgrade || :
# Build and install for the running kernel. --force rebuilds a module version
# that is already built (same-version package updates). Kernels installed
# later are handled by DKMS's kernel-install plugin and dkms.service.
if [ -e "/lib/modules/$(uname -r)/build/Makefile" ]; then
    dkms build -m %{dkms_name} -v %{version} --force || :
    dkms install -m %{dkms_name} -v %{version} --force || :
else
    echo "vgsp-dkms: no kernel headers for $(uname -r); install kernel-devel-$(uname -r)," \
         "then run: dkms install -m %{dkms_name} -v %{version}" >&2
fi

%preun
# Unregister this version from all kernels. On a same-version package update,
# --rpm_safe_upgrade makes DKMS skip this so the new build stays installed.
dkms remove -m %{dkms_name} -v %{version} -q --all --rpm_safe_upgrade || :

%files
%license LICENSE
%doc README.vgsp-dkms
%{_usrsrc}/%{dkms_name}-%{version}/
%{_modprobedir}/vgsp-dkms.conf

%changelog
* Sat Dec 19 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.6-1
- Remove all embedded Turing firmware/registry hex headers; load firmware via request_firmware()

* Thu Dec 17 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.5-1
- Bump default version to 1.0.5 and exclude local golden-mme-*.h headers

* Mon Dec 14 2026 Jonáš Svatoš <jonas.svatos@nfa.cz> - 1.0.4-1
- Initial DKMS RPM for Enterprise Linux 10, mirroring vgsp-dkms .deb 1.0.4
