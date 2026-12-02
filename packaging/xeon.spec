%global ver %{!?xeon_version:0.1.0}%{?xeon_version}

Name:           xeon
Version:        %{ver}
Release:        1%{?dist}
Summary:        Vulkan-accelerated Wayland stacking compositor with hot-reloadable effects
License:        GPL-2.0-only
URL:            https://xunflash.github.io/xeon/
Source0:        xeon-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  gettext
BuildRequires:  glslc
BuildRequires:  meson >= 0.59.0
BuildRequires:  ninja-build
BuildRequires:  pkgconfig(cairo)
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(libdrm)
BuildRequires:  pkgconfig(libinput) >= 1.26
BuildRequires:  pkgconfig(libpng)
BuildRequires:  pkgconfig(librsvg-2.0) >= 2.46
BuildRequires:  pkgconfig(libsfdo-basedir) >= 0.1.3
BuildRequires:  pkgconfig(libsfdo-desktop) >= 0.1.3
BuildRequires:  pkgconfig(libsfdo-icon) >= 0.1.3
BuildRequires:  pkgconfig(libxml-2.0)
BuildRequires:  pkgconfig(pangocairo)
BuildRequires:  pkgconfig(pixman-1)
BuildRequires:  pkgconfig(systemd)
BuildRequires:  pkgconfig(vulkan)
BuildRequires:  pkgconfig(wayland-protocols) >= 1.39
BuildRequires:  pkgconfig(wayland-server) >= 1.22.90
BuildRequires:  pkgconfig(wlroots-0.20) >= 0.20.1
BuildRequires:  pkgconfig(xcb)
BuildRequires:  pkgconfig(xcb-ewmh)
BuildRequires:  pkgconfig(xcb-icccm)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  pkgconfig(xwayland) >= 21.1.9
BuildRequires:  scdoc
BuildRequires:  systemd-rpm-macros

Recommends:     xorg-x11-server-Xwayland
Recommends:     xdg-desktop-portal-wlr

%description
Xeon is a wlroots 0.20 Wayland stacking compositor forked from labwc 0.20.3.
It introduces a hot-reloadable C plugin ABI and a native Vulkan 1.1 visual
effects plugin (libxeon-fx.so) providing Dual Kawase frosted blur, Liquid Glass
refraction, analytical SDF corner rounding, hollow Gaussian drop shadows,
120 Hz spring animations, and a Deck Carousel window switcher.

%prep
%autosetup -n xeon-%{version}

%build
%meson \
  -Dxwayland=enabled \
  -Dplugins=enabled \
  -Dlabnag=disabled \
  -Dman-pages=enabled \
  -Dnls=enabled \
  -Dsystemd-session=enabled
%meson_build

%install
%meson_install
install -Dm644 README.md %{buildroot}%{_datadir}/doc/xeon/README.md
install -Dm644 CHANGELOG.md %{buildroot}%{_datadir}/doc/xeon/CHANGELOG.md
%find_lang %{name}

%files -f %{name}.lang
%license LICENSE
%{_bindir}/xeon
%{_bindir}/xeon-sensible-terminal
%dir %{_libdir}/xeon
%dir %{_libdir}/xeon/plugins
%{_libdir}/xeon/plugins/libxeon-fx.so
%{_datadir}/wayland-sessions/xeon.desktop
%{_datadir}/xdg-desktop-portal/xeon-portals.conf
%{_datadir}/icons/hicolor/scalable/apps/xeon.svg
%{_datadir}/icons/hicolor/scalable/apps/xeon-symbolic.svg
%{_datadir}/doc/xeon/
%{_mandir}/man1/xeon.1*
%{_userunitdir}/xeon-session.target

%changelog
* Wed Dec 02 2026 Xeon Maintainers <noreply@github.com> - 0.1.0-1
- Initial release of Xeon
