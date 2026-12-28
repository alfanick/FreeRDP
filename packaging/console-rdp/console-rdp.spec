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
Summary: @CORE_SUMMARY@
License: @CORE_LICENSE@
URL: @CORE_HOMEPAGE@
Packager: @CONTACT@
Vendor: @VENDOR@
BugURL: @BUGS@
BuildRequires: systemd-rpm-macros
Requires: python3, openssl, systemd, iproute, coreutils, fuse3
Requires: %{backend_requires}
Recommends: python3-gobject-base, zenity
%description
@CORE_DESCRIPTION@

%package web
Summary: @WEB_SUMMARY@
License: @WEB_LICENSE@
URL: @WEB_HOMEPAGE@
Requires: console-rdp%{?_isa} = %{version}-%{release}

%description web
@WEB_DESCRIPTION@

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
%license /usr/share/licenses/console-rdp
/usr/share/metainfo/io.github.alfanick.ConsoleRDP.metainfo.xml
/usr/share/man/man1/console-rdp.1*
/usr/share/bash-completion/completions/console-rdp
/usr/share/zsh/site-functions/_console-rdp
/usr/share/fish/vendor_completions.d/console-rdp.fish
/usr/share/man/man1/rdpctl.1*
/usr/share/bash-completion/completions/rdpctl
/usr/share/zsh/site-functions/_rdpctl
/usr/share/fish/vendor_completions.d/rdpctl.fish
/usr/share/man/man1/rdp-location.1*
/usr/share/bash-completion/completions/rdp-location
/usr/share/zsh/site-functions/_rdp-location
/usr/share/fish/vendor_completions.d/rdp-location.fish
/usr/share/man/man5/console-rdp.conf.5*

%files web
/usr/bin/console-rdp-web
/usr/lib/console-rdp-web
/usr/share/doc/console-rdp-web
%license /usr/share/licenses/console-rdp-web
/usr/share/metainfo/io.github.alfanick.ConsoleRDP.Web.metainfo.xml
/usr/share/man/man1/console-rdp-web.1*
/usr/share/bash-completion/completions/console-rdp-web
/usr/share/zsh/site-functions/_console-rdp-web
/usr/share/fish/vendor_completions.d/console-rdp-web.fish

%changelog
@CHANGELOG@
