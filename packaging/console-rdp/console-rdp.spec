# The private fork must never satisfy an application's external SONAME dependency.
%global __provides_exclude ^libconsole-rdp-.*
%global __requires_exclude ^libconsole-rdp-.*
%global debug_package %{nil}
%global __brp_check_rpaths %{nil}
%global __brp_python_bytecompile %{nil}
Name: console-rdp
Version: %{product_version}
Release: 1%{?dist}
Summary: Native RDP sharing for an existing X11 desktop
License: Apache-2.0 AND MIT AND BSD-2-Clause AND GPL-3.0-or-later
URL: https://alfanick.github.io/FreeRDP/
BuildRequires: systemd-rpm-macros
Requires: python3, openssl, systemd, iproute, coreutils, fuse3, libX11
%description
Console RDP shares one monitor in the logged-in user's X11 session.
Run console-rdp setup as that desktop user to enable it.
Upgrades restart running Console RDP services. Remote clients must reconnect.

%install
mkdir -p %{buildroot}
cp -a %{stage}/usr %{buildroot}/

# On upgrade it is the incoming package that knows to request a restart.
# Do not preset the service for all users. Setup is opt-in per desktop.
%posttrans
%systemd_user_posttrans_with_restart console-rdp.service

%files
/usr/bin/console-rdp
/usr/bin/rdpctl
/usr/bin/rdp-location
/usr/lib/console-rdp
/usr/lib/systemd/user/console-rdp.service
/usr/share/doc/console-rdp
