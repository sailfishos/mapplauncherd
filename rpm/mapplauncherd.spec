%bcond_without selinux

Name:       mapplauncherd
Summary:    Application launcher for fast startup
Version:    4.2.16
Release:    1
License:    LGPLv2+
URL:        https://github.com/sailfishos/mapplauncherd
Source0:    %{name}-%{version}.tar.bz2
Source1:    booster-cgroup-mount.service
Source2:    mapplauncherd-identity.socket
Source3:    mapplauncherd-identity@.service
Source4:    mapplauncherd-native-identity.socket
Source5:    mapplauncherd-native-identity@.service
Requires:   systemd-user-session-targets
Requires:   sailjail
Requires(post): /sbin/ldconfig
Requires(postun): /sbin/ldconfig
Requires(pre):  sailfish-setup
BuildRequires:  extra-cmake-modules
BuildRequires:  pkgconfig(libshadowutils)
BuildRequires:  pkgconfig(systemd)
BuildRequires:  pkgconfig(dbus-1)
BuildRequires:  pkgconfig(libcap)
BuildRequires:  pkgconfig(glib-2.0)
%if %{with selinux}
BuildRequires:  pkgconfig(libselinux)
%endif
BuildRequires:  cmake

%description
Application invoker and launcher daemon that speed up
application startup time and share memory. Provides also
functionality to launch applications as single instances.


%package devel
Summary:    Development files for launchable applications
Requires:   %{name} = %{version}-%{release}

%description devel
Development files for creating applications that can be launched
using mapplauncherd.

%package cgroup
Summary:    Service files for booster cgroup mount
Requires:   %{name} = %{version}-%{release}

%description cgroup
Scripts and services files for application launcher to mount
booster cgroup at startup.

%package identity
Summary:    Authenticated application identity reporting for Silica boosters
Requires:   %{name} = %{version}-%{release}
Requires(pre): shadow-utils

%description identity
Collects launch records for window auditing and Secrets ownership checks.

%pre identity
getent group mapplauncherd-identity >/dev/null || groupadd -r mapplauncherd-identity

%prep
%autosetup -n %{name}-%{version}

%build
export BUILD_TESTS=1
export MEEGO=1
unset LD_AS_NEEDED

rm -f CMakeCache.txt
%cmake -DWITH_SELINUX:BOOL=%{with selinux}
%cmake_build

%install
%cmake_install

# Don't use %exclude, remove at install phase
rm -f %{buildroot}/usr/share/fala_images/fala_qml_helloworld

mkdir -p %{buildroot}%{_userunitdir}/user-session.target.wants
ln -s ../booster-generic.service %{buildroot}%{_userunitdir}/user-session.target.wants/

mkdir -p %{buildroot}%{_datadir}/mapplauncherd/privileges.d

install -D -m 0755 %{SOURCE1} %{buildroot}%{_unitdir}/booster-cgroup-mount.service
mkdir -p %{buildroot}%{_unitdir}/multi-user.target.wants
ln -s ../booster-cgroup-mount.service %{buildroot}%{_unitdir}/multi-user.target.wants/

install -D -m 0755 scripts/booster-cgroup-mount %{buildroot}/usr/lib/startup/booster-cgroup-mount

install -m 0644 %{SOURCE2} %{SOURCE3} %{SOURCE4} %{SOURCE5} %{buildroot}%{_unitdir}/
mkdir -p %{buildroot}%{_unitdir}/sockets.target.wants
ln -s ../mapplauncherd-identity.socket %{buildroot}%{_unitdir}/sockets.target.wants/
ln -s ../mapplauncherd-native-identity.socket %{buildroot}%{_unitdir}/sockets.target.wants/

%post -p /sbin/ldconfig

%postun -p /sbin/ldconfig

%post identity
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload
    systemctl start mapplauncherd-identity.socket
    systemctl start mapplauncherd-native-identity.socket
fi

%preun identity
if [ "$1" -eq 0 ] && [ -d /run/systemd/system ]; then
    systemctl stop mapplauncherd-identity.socket
    systemctl stop mapplauncherd-native-identity.socket
fi

%postun identity
if [ -d /run/systemd/system ]; then
    systemctl daemon-reload
fi

%files
%license COPYING.LESSER
%dir %{_datadir}/mapplauncherd
%dir %{_datadir}/mapplauncherd/privileges.d
%{_bindir}/invoker
%{_bindir}/single-instance
%{_libdir}/libapplauncherd.so.*
%attr(2755, root, privileged) %{_libexecdir}/mapplauncherd/booster-generic
%{_userunitdir}/booster-generic.service
%{_userunitdir}/booster-generic@.service
%{_userunitdir}/user-session.target.wants/booster-generic.service

%files devel
%{_includedir}/applauncherd/*
%{_includedir}/mapplauncherd/identitylookup.h
%{_libdir}/libmapplauncherdidentity.a
%{_libdir}/libapplauncherd.so
%{_libdir}/pkgconfig/*.pc

%files cgroup
%{_unitdir}/booster-cgroup-mount.service
%{_unitdir}/multi-user.target.wants/booster-cgroup-mount.service
# Intentionally hardcoded so that this always lives in the same place
%dir /usr/lib/startup
/usr/lib/startup/booster-cgroup-mount


%files identity
%attr(2755,root,mapplauncherd-identity) %{_libexecdir}/mapplauncherd/booster-identity-client
%{_libexecdir}/mapplauncherd/booster-identity-writer
%{_unitdir}/mapplauncherd-identity.socket
%{_unitdir}/mapplauncherd-identity@.service
%{_unitdir}/sockets.target.wants/mapplauncherd-identity.socket
%{_unitdir}/mapplauncherd-native-identity.socket
%{_unitdir}/mapplauncherd-native-identity@.service
%{_unitdir}/sockets.target.wants/mapplauncherd-native-identity.socket
