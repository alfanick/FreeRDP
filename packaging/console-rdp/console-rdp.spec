# The private fork must never satisfy an application's external SONAME dependency.
%global __provides_exclude ^libconsole-rdp-.*
# The packager combines elfdeps output into common libraries and one rich
# dependency so automatic scanning cannot accidentally require both backends.
%global __requires_exclude_from ^/usr/lib/console-rdp/(x11|portal)/.*
%global debug_package %{nil}
%global __brp_check_rpaths %{nil}
%global __brp_python_bytecompile %{nil}
Name: console-rdp
Version: %{product_version}
Release: 1%{?dist}
Summary: Native RDP sharing for an existing X11 or Wayland desktop
License: Apache-2.0 AND MIT AND BSD-2-Clause AND GPL-3.0-or-later
URL: https://alfanick.github.io/FreeRDP/
BuildRequires: systemd-rpm-macros
Requires: python3, openssl, systemd, iproute, coreutils, fuse3
Requires: %{backend_requires}
Recommends: python3-gobject-base, zenity
%description
Console RDP shares one monitor in the logged-in user's X11 or Wayland session.
Run console-rdp setup as that desktop user to enable it.
Upgrades restart running Console RDP services. Remote clients must reconnect.

%package web
Summary: Browser access to an existing Console RDP desktop
License: Apache-2.0 AND MIT AND ISC AND BSD-2-Clause AND BSD-3-Clause AND Zlib AND CC-BY-4.0
Requires: console-rdp%{?_isa} = %{version}-%{release}

%description web
Run console-rdp-web from your desktop terminal with Tailscale connected.

%install
mkdir -p %{buildroot}
cp -a %{stage}/usr %{buildroot}/
cp -a %{web_stage}/usr %{buildroot}/

# On upgrade it is the incoming package that knows to request a restart.
# Do not preset the service for all users. Setup is opt-in per desktop.
%posttrans
%systemd_user_posttrans_with_restart console-rdp.service console-rdp-telemetry.service

%preun
if [ "$1" -eq 0 ]; then /usr/lib/console-rdp/stop-telemetry || :; fi

%files
/usr/bin/console-rdp
/usr/bin/rdpctl
/usr/bin/rdp-location
/usr/share/applications/io.github.alfanick.ConsoleRDP.desktop
/usr/lib/console-rdp
/usr/lib/systemd/user/console-rdp.service
/usr/lib/systemd/user/console-rdp-telemetry.service
/usr/share/doc/console-rdp

%files web
/usr/bin/console-rdp-web
/usr/lib/console-rdp-web
/usr/share/doc/console-rdp-web
