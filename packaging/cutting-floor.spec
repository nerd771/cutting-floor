%global debug_package %{nil}

Name:           cutting-floor
Version:        1.0.0
Release:        1%{?dist}
Summary:        Minimal darkroom photo editor with a Daido Moriyama black-and-white look

License:        GPL-3.0-or-later
URL:            https://github.com/nerd771/cutting-floor
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  cmake
BuildRequires:  ninja-build
BuildRequires:  gcc-c++
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtsvg-devel
BuildRequires:  exiv2-devel
BuildRequires:  libjpeg-turbo-devel
BuildRequires:  pkgconf-pkg-config
BuildRequires:  desktop-file-utils

Requires:       qt6-qtbase
Requires:       qt6-qtsvg
Requires:       exiv2-libs
Requires:       libjpeg-turbo
Requires:       hicolor-icon-theme

%description
Cutting Floor is a fast, minimalist darkroom for JPEG photos from old digital
cameras. Everything lives in one pure-black window: a live RGB and luma
histogram with clipping readouts, levels, white balance, interactive crop and
straighten, and a Daido Moriyama-inspired black-and-white mode with hard
contrast and deterministic film grain.

Proxies are decoded at DCT scale with libjpeg-turbo and kept in an LRU cache,
while full-resolution export runs on a background thread and preserves EXIF,
IPTC and XMP metadata through Exiv2. Supports JPEG, PNG, WebP and BMP.

%prep
%autosetup

%build
%cmake -GNinja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
%cmake_build

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{name}.desktop

%files
%license LICENSE
%doc README.md
%{_bindir}/%{name}
%{_datadir}/applications/%{name}.desktop
%{_datadir}/icons/hicolor/scalable/apps/%{name}.svg
%{_datadir}/icons/hicolor/48x48/apps/%{name}.png
%{_datadir}/icons/hicolor/128x128/apps/%{name}.png
%{_datadir}/icons/hicolor/256x256/apps/%{name}.png

%changelog
* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.0.0-1
- Initial release of Cutting Floor 1.0.0
