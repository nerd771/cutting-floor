%global debug_package %{nil}

Name:           cutting-floor
Version:        1.12.1
Release:        1%{?dist}
Summary:        Fast frameless darkroom photo editor for JPEG/DNG with Canon SELPHY printing, touch gestures, 35 mm TABLE film and six presets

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
BuildRequires:  LibRaw-devel
BuildRequires:  libusb1-devel
BuildRequires:  lcms2-devel
BuildRequires:  pkgconf-pkg-config
BuildRequires:  desktop-file-utils

Requires:       qt6-qtbase
Requires:       qt6-qtsvg
Requires:       qt6-qtimageformats
Requires:       exiv2-libs
Requires:       libjpeg-turbo
Requires:       LibRaw
Requires:       libusb1
Requires:       lcms2
Requires:       systemd-udev
Recommends:     cups
Recommends:     gutenprint-cups
Requires:       hicolor-icon-theme

%description
Cutting Floor is a fast, minimalist darkroom for JPEG and DNG RAW photos from
old digital cameras (including the Ricoh Caplio GX100 DNG workflow). Everything lives in one frameless graphite-dark window with custom
window controls: a live RGB and luma histogram with clipping readouts,
brightness, contrast, highlights, shadows, levels with Pick Black / Pick White
eyedroppers, white balance, interactive crop and rotate controls with a Level
horizon tool, colour tools and six non-destructive presets (RICOH POS,
EMERALD CCD, WARM SNAP, INDOOR, SOFT SILVER, RICOH GRIT) with a shared
Intensity slider, calibrated on real Ricoh GX100 and Sony DSC-F828 frames.

Proxies are decoded at DCT scale with libjpeg-turbo and kept in an LRU cache,
while full-resolution export runs on a background thread. Save Copy produces a
JPEG copy; Export As supports JPEG, PNG, WebP and TIFF with long-edge resizing,
quality / compression control and target file-size fitting. EXIF, IPTC and XMP
metadata are preserved through Exiv2. Supports JPEG, PNG, WebP, BMP, TIFF and DNG
RAW input (decoded through thread-safe libraw_r).
Per-photo edit sessions (including undo history) are remembered while browsing
folders, edited thumbnails update live, and the filmstrip context menu offers
Copy/Paste Settings, batch Save Copy for multi-selected photos, Remove Photo
and Delete Photo + Source File (to Trash). Cutting Floor 1.3 adds a two-tab
workflow: TABLE is a virtualised 35 mm contact sheet with film perforations,
frame numbers, rebate text, red wax-pencil picks and JSON-persisted picks;
DEVELOP is the full editor. Cutting Floor 1.4 adds a hold-Space Quick Look
preview on TABLE with background screen-sized decoding, neighbour prefetch,
keyboard navigation and pick/develop actions while held, plus crisper,
higher-contrast film strip typography and spacing clear of the perforations.
Cutting Floor 1.5 adds direct R / Shift+R rotation on TABLE and in Quick Look,
original-before-_edited folder sorting, Saturation / Vibrance with Cyan / Green
/ Red colour-balance shifts, Defringe and chroma-only noise reduction,
quick Original / 2048 / 1600 px presets in Export As, Copy/Paste Settings
(No Crop), and a quick horizontal scroll slider below the DEVELOP filmstrip.
Cutting Floor 1.6 is a performance and efficiency release: LTO, section
garbage collection, portable runtime AVX2/FMA dispatch via IFUNC target_clones
(x86-64-v3 + generic x86-64 fallback), row-streamed LUT/colour/
defringe/chroma/histogram loops, compact Grayscale8 / RGB888 thumbnail caches
with RAM-adaptive budgets, lazy TABLE/DEVELOP construction, deferred folder
tree scan, single-open DCT JPEG decode with embedded EXIF orientation parse,
bounded active+neighbours proxy cache, automatic memory trimming after idle/
mode/folder/export, and 16 ms coalesced slider rendering.
Cutting Floor 1.7 lightens the DEVELOP left panel with seven collapsible
sections (LIGHT, LEVELS, WHITE BALANCE, COLOR, CROP & ROTATE, LENS / SENSOR,
PRESETS) with instant show/hide, per-section dirty dots and reset, header
quick actions, QSettings layout persistence and a right-click Solo Mode /
Expand All / Collapse All / Reset Layout menu. PRESETS hosts compact preset
cards with their own controls and parameters. Preset activation, section
resets, per-section dirty indicators and C/B
hotkey auto-expansion/scroll are all event-driven with no timers, keeping
the idle profile at zero periodic wakeups.
Cutting Floor 1.7.1 fixes DEVELOP magnification quality: the zoom percentage
and 1:1 button are now relative to the real oriented/cropped original pixels
(1:1 == one image pixel per physical screen pixel, DPI-aware), instead of the
1920 px proxy. A lazy single active-frame full-resolution geometry buffer plus
a processed viewport ROI overlay keeps 100%/127% views crisp like Gwenview;
the proxy remains for Fit and instant slider drags, with an 80 ms single-shot
debounce before the sharp ROI swap. Large buffers use a fixed 4 MB mmap
threshold so returning to Fit/another frame/TABLE frees RSS immediately.
Proxy JPEG decoding now chooses a DCT source >= 1.5x target (>= 2048 px for
image proxies) before smooth downsampling; non-JPEG proxies decode full then
smooth-scale. Hold-Space Quick Look is verified at 1920 px DCT + smooth.
Cutting Floor 1.7.2 fixes the DEVELOP bottom strip layout: the filmstrip
height is derived dynamically from label font metrics, thumbnail frame, a
5 px horizontal QScrollBar (ScrollBarAsNeeded, dark track/handle) and 6 px
bottom padding; the pinned QUICK SAVE footer is matched to the exact same
height and the right panel reserves the same 10 px bottom margin, so both
halves align and the active frame/labels/scrollbar/buttons never touch the
window edge. The DEVELOP controls scroll area now reports a compact
minimumSizeHint so expanding all sections cannot inflate the window beyond
1080p, and frameless maximize was verified against a left+bottom panel strut.
Cutting Floor 1.7.3 adds a Sharpness slider (0..100) to LENS / SENSOR: a
luminance unsharp mask (3x3 Gaussian luma high-pass, equal RGB delta, no
colour fringe) applied after the colour or monochrome pipeline and exported/ROI
rendered identically. Removes the redundant folder-name chip right of the
DEVELOP tab (TABLE tab already opens the contact sheet) and ensures the
section label reads LENS / SENSOR.
Cutting Floor 1.8 merges QUICK SAVE · JPEG and the Filmstrip into one
full-width bottom dock with a single top divider, full-height vertical
separator, comfortable button padding and a 13 px scrollbar (9 px handle).
Saved/overwritten frames get a small #E03A32 dot persisted in saved.json
next to picks.json; R / Shift+R also accepts Ukrainian к/К; Backspace deletes TABLE
frames to Trash after a dark Enter/Esc confirmation with focus/counter/cache
cleanup; camera names are highlighted in Kodak yellow #FFB800 while the rest
of EXIF stays neutral and EV is parsed from ExposureBiasValue; DEVELOP uses a
normal light-grey filename with a subtle divider; circular ? help popups
document TABLE and DEVELOP shortcuts; and Clarity (-100..100) adds
luminance-only local midtone contrast in LIGHT using a resolution-scaled
two-pass separable box blur with preallocated scratch buffers and CF_HOT_SIMD
kernels (15 IFUNC families / 45 clone symbols, zero AVX outside v3).
Cutting Floor 1.9 fixes the LENS / SENSOR header tracking so the word SENSOR no
longer reads as "SENS OR"; repairs Crop handle dragging on ThinkPad TrackPoint
and mixed Wayland pointer/touchpad events with explicit pressed-state tracking,
14 px corner / 12 px edge hit zones, safe grab/focus/leave/ungrab/touch-cancel
handling and optional CF_DEBUG_INPUT=1 diagnostics; adds Ctrl+Shift+C/V
Copy/Paste Settings with Ukrainian layout support (с/С for Copy, м/М for Paste; physical C/V keys),
menu entries Copy Settings (With Crop & Rotate) and Paste Settings (No Crop),
and Undo integration; persists live per-photo edit sessions keyed by canonical
path with white edited dots on TABLE and Filmstrip; raises the default JPEG
quality to 100 (including Export As and migration of the old stored 92 default
under jpegQualityMigratedV19) and adds read-only DNG RAW support via libraw_r:
embedded JPEG thumbnail fast path with half-size demosaic fallback, half-size
Develop proxies, full-resolution decoding only for the active frame/export,
Exiv2 + LibRaw EXIF fallback, DNG badges on TABLE/Filmstrip, disabled Overwrite
with "RAW files are read-only — saves as JPEG", and Save Copy / Export writing
name_edited.jpg at quality 100 while keeping the source .dng untouched.
Cutting Floor 1.9.1 redraws the TABLE 35 mm film strips for instant legibility
on the pure #000000 table: 7 px black gaps between rows, #161616 film body,
1 px #424242/#3C3C3C/#3E3E3E edges, separate 15/14/13/11 px sprocket bands
(COLS 4/5/6/8) with rounded #484848 holes (9-11 x 8 px, 6-8 per frame) on
#2A2A2A outlines with #5A5A5A top highlights, 17 px upper/lower metadata
bands (#F0F0F0 frame numbers, #D6D6D6 filenames, Kodak #FFB800 camera names,
#C8C8C8 EXIF and #AEAEAE CF 400), 6 px #161616 inter-frame bridges with
1 px #262626 dividers, and a clean #3E3E3E vertical cut that truncates an
incomplete last row while leaving clean black table to the right. The
sprocket band is rendered once into a small DPR-aware QPixmap cache keyed by
strip width / COLS / devicePixelRatio and blitted with drawPixmap per row,
so scrolling keeps 60 FPS and idle stays at 0.0-0.2% CPU.
Cutting Floor 1.10.1 fixes Canon SELPHY USB detection and permissions after
hardware verification with a real CP740: lsusb reports 04a9:3171 and
selphy_print backend_canonselphy.c (v0.105) confirms USB_PID_CANON_CP200
0x307C / USB_PID_CANON_CP740 0x3171. The udev rule (99-cutting-floor-selphy.rules)
now explicitly invokes RUN{builtin}+="uaccess" (needed because 99 >
73-seat-late.rules) for 04a9:307c, 04a9:3171 and all Canon USB printer-class
devices, and %%post reapplies uaccess ACL to already-connected 04a9 hardware.
detectPrinters() lists every connected 04a9 SELPHY/printer device (supported
table + known legacy IDs from selphy_print), keeps libusb_open() failures in
DeviceInfo (LIBUSB_ERROR_ACCESS / BUSY / NO_DEVICE code + canonical name +
text) and shows the exact cause in the PRINTER status instead of hiding it
behind "not found"; Print auto-selects the connected Model (CP740 when a
CP740 is found, even with Dry Run selected). printDirect() reports exact
libusb error descriptions as well.
Cutting Floor 1.11.1 fixes the remaining CollapsibleSection header spacing bug:
Noto Sans Bold at 11 px inherited PreferFullHinting and 0.3 px absolute
letter-spacing, which snapped advances to whole pixels and produced a visible
2 px hole between S and O in "LENS / SENSOR". Section headers now use
PreferVerticalHinting with minimal 0.0625 px tracking and a single kerning-
enabled drawText(TextSingleLine); S-E, S-O and O-R gaps are all 1 px at 1920x1080.
Cutting Floor 1.12.1 replaces the application icon with a dark rounded
tile featuring a white line-art camera, Kodak-orange lens ring and viewfinder
frame brackets. The new artwork is shipped as the embedded runtime SVG for the
window/header icon, installed hicolor scalable SVG and 48/128/256 px PNGs, and
updated assets/cutting-floor.svg + assets/cutting-floor-{48,128,256}.png.
Cutting Floor 1.12 replaces the retired legacy B&W preset with six
non-destructive presets in a compact 2x3 PRESETS grid (RICOH POS, EMERALD CCD,
WARM SNAP, INDOOR, SOFT SILVER, RICOH GRIT) sharing one Intensity 0-100 slider;
clicking a chip never overwrites manual sliders (EditParams stores activePreset
and presetIntensity, combinePreset layers the recipe on top; Defringe/Chroma NR
use max + 25 percent of the weaker request), repeated click toggles off and
activePreset None is an instant bypass. Active chips use Kodak Yellow #FFB800;
B/Shift+B (EN/UA и/И) toggle SOFT SILVER/RICOH GRIT, auto-expand PRESETS while
respecting Solo Mode and never steal Space. The pipeline order is Chroma NR ->
Defringe -> per-channel tone LUT (WB, brightness, levels, tone regions,
contrast with preset soft-knee headroom and filmic toe/shoulder) -> colour
grade -> monochrome channel mixer (Red/Green/Cyan and Temp/Tint before
grayscale) -> Clarity -> Sharpness, so cleanup precedes contrast and filters
act optically. Recipes were calibrated over 6 rounds on 31 read-only real
frames (Ricoh GX100 JPEG/DNG and Sony DSC-F828 RGBE, including all May/June
required frames) with contact sheets and clipping/noise metrics; final
channel clipping stays at or below 0.09 percent and monochrome presets produce
exact R=G=B with maxDiff 0. Legacy edits/session/QSettings keys are silently
ignored and unknown section keys are pruned on load; runtime IFUNC target_clones
("default" + "arch=x86-64-v3") gives 14 families / 42 clone symbols with zero
AVX-512. Tests: engine 2057, state 651, print 219, touch 229, ui 784 checks.
Cutting Floor 1.11 fixes Copy/Paste Settings and per-frame UI sync around a
single canonical-path EditParams store and a unified applyParamsToUi() path:
Paste pushes Undo first, writes the canonical session, updates every slider,
numeric read-out, dirty dot/reset glyph, Crop aspect/rect and preset chip/Intensity,
then re-renders preview/full-res ROI/histogram; returning to an edited frame
restores the exact controls and crop rectangle. DEVELOP sliders gain an
active row (click slider/name/row, subtle Kodak Yellow #FFB800 accent) with
+ / = / Numpad+ (+1), - / Numpad- (-1), Shift (+/-5; Angle 0.1 deg / 1.0 deg),
English/Ukrainian layouts, autorepeat and 380 ms coalesced Undo, while Space
stays before/after; clicking the value opens a fixed-width inline QLineEdit
(#141414, #666/#FFB800 border, select-all) accepting +/-, . or comma, clamping
and applying one Undo on Enter/focus-out, cancelling on Esc, with all global
single-letter shortcuts (including Backspace/Delete) blocked while focused.
Crop Original full-frame corners are hit-tested before the imageRect gate with
shared corner -> side -> move -> new rect priority (mouse/TrackPoint 18/14 px,
touch 26/24 px) on landscape, portrait, rotated and straightened photos, and
entering Crop no longer discards a committed crop after a cropped document.
TABLE gains a 10-deep metadata-only Trash LIFO buffer: Ctrl+Z / Ctrl+я restores
the last deleted JPEG/TIFF/DNG from trashPath (with Freedesktop .trashinfo
fallback by Path= and metadata cleanup), refuses overwrite, restores session
EditParams, picks and saved JSON, inserts in sorted order, selects the frame
and updates counts; missing trash files prune the stale entry with a clear
message. DEVELOP Ctrl+Z remains edit-only, deletion toast mentions Ctrl+Z, and
TIFF (.tif/.tiff) input is now recognized. Help popups document the new keys.
Cutting Floor 1.10 adds full touchscreen and multitouch control for Fedora
KDE Plasma/Wayland tablets and touch laptops while preserving mouse and
TrackPoint behavior: shared QScroller TouchGesture (never mouse gesture)
inertial scrolling on FOLDERS, TABLE, DEVELOP sidebar, Filmstrip, Print
PRINT/CALIBRATE panels and combo lists with ScrollPerPixel, OvershootAlwaysOff,
10 px drag threshold (13 px Filmstrip), 60 FPS; QTouchEvent::points() handling
with explicit TouchCancel resets and CF_DEBUG_INPUT touch logging; TABLE tap
select, double-tap DEVELOP, 450 ms long-press Hold Space preview (motion
cancels, release closes), two-finger pinch switching COLS 8/6/5/4 with
1.25x/0.80x hysteresis and temporary QScroller pause; DEVELOP canvas anchored
two-finger pinch zoom + pan during gesture using fast proxy, honest full-res
1:1 ROI after TouchEnd or 110 ms pause, release on Fit with malloc_trim(0);
one-finger pan when zoomed, Fit horizontal swipe (>=90 px, |dx|>1.5|dy|)
previous/next, double-tap Fit<->1:1 at tapped pixel, long-press before/after;
Crop touch handles with 26/24 px invisible hit zones, second finger cancels
unfinished crop drag and switches to pinch/pan; sliders protect from scroll
(vertical drag scrolls panel without changing value or creating Undo,
horizontal/120 ms hold adjusts, double-tap resets, TouchCancel restores);
hidden touch padding for ?/reset/headers, 11 px scrollbars (13 px Filmstrip),
Print preview drag + pinch cropZoom, ? popups close on tap outside.
Cutting Floor 1.9.2 refines the TABLE contact sheet: the film-slot aspect is
derived asynchronously from the folder's decoded frames (4:3 default, 3:2 when
3:2 is the majority) so 4:3 Ricoh GX100/F828 frames fill the slot width with no
black side bars, while other-aspect/portrait frames sit directly on the #161616
film body; the 1 px frame, white focus brackets and red Pick wax ring hug the
actual imageRect. Frame gaps are 14/12/10/8 px for COLS 4/5/6/8 with a 1 px
#262626 divider, 4 px text insets, per-frame clipRect metadata, >=8 px between
frame number and middle-elided filename, CF 400 only on COLS 4/5, 3 px vertical
air and 8 px black row gaps. Perforation is calmer: 16/15 px cached bands, 8x10
(or 7x9) rounded holes at ~2.35x pitch, #2C2C2C fill, #1F1F1F outline and
#2E2E2E/#2C2C2C edges.
Cutting Floor 2.0 adds a compact Print module for Canon SELPHY CP-200
(04a9:307c) and CP740 (04a9:3171) with an embedded direct USB backend
(libusb-1.0 + selphy_print canonselphy protocol: 12-byte init + 3 x
(12-byte plane header + native Y/M/C plane), kernel usblp detach/reattach,
status/error/paper-ID/timeout handling and optional CUPS/Gutenprint fallback
or Dry Run PNG/RAW export). It includes 1-sheet color calibration targets
(Photo Sweep 3x3/4x3, Neutral & Color Reference, Gray Cast Matrix 3x3),
atomic JSON profiles in ~/.config/cutting-floor/print_profiles.json with
embedded ICC export/import, parametric 1D LUT + 3-zone shadow/global/highlight
gray balance (IFUNC default + x86-64-v3), optional lcms2 ICC transforms,
soft-proof preview, full-resolution Cutting Floor rendering (DNG/libraw_r,
presets, Clarity), a black Print dialog with Borderless Fill drag / Fit with
Border, a bold Overwrite-styled Print button left of ? on TABLE (Qt::NoFocus)
and Ctrl+P on both tabs. The udev uaccess rule installs to
/usr/lib/udev/rules.d/99-cutting-floor-selphy.rules.

%prep
%autosetup

%build
%cmake -GNinja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
%cmake_build

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{name}.desktop
if command -v udevadm >/dev/null 2>&1; then
  udevadm verify %{buildroot}%{_udevrulesdir}/99-cutting-floor-selphy.rules
fi

%post
if [ -x /usr/bin/udevadm ]; then
  /usr/bin/udevadm control --reload-rules >/dev/null 2>&1 || :
  # Re-apply uaccess ACL for already-connected Canon SELPHY devices as well
  # as future hotplugs (RUN{builtin}+="uaccess" in the installed rule).
  /usr/bin/udevadm trigger --subsystem-match=usb --attr-match=idVendor=04a9 --action=change --settle >/dev/null 2>&1 || :
  /usr/bin/udevadm trigger --subsystem-match=usb --action=add >/dev/null 2>&1 || :
fi

%postun
if [ -x /usr/bin/udevadm ]; then
  /usr/bin/udevadm control --reload-rules >/dev/null 2>&1 || :
fi

%files
%license LICENSE
%doc README.md
%{_bindir}/%{name}
%{_datadir}/applications/%{name}.desktop
%{_datadir}/icons/hicolor/scalable/apps/%{name}.svg
%{_datadir}/icons/hicolor/48x48/apps/%{name}.png
%{_datadir}/icons/hicolor/128x128/apps/%{name}.png
%{_datadir}/icons/hicolor/256x256/apps/%{name}.png
%{_udevrulesdir}/99-cutting-floor-selphy.rules

%changelog
* Sat Jan 02 2027 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.12.1-1
- Replace the application icon with the new dark rounded-tile camera artwork
  (white line-art camera, Kodak-orange lens ring, viewfinder brackets):
  update assets/cutting-floor.svg, assets/cutting-floor-48/128/256.png and
  src/resources/icons/cutting-floor.svg (window/header runtime icon); update
  README and version to 1.12.1; rebuild Release, tests and RPM

* Thu Dec 31 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.12.0-1
- Replace the retired legacy B&W preset and its render path with six
  non-destructive presets in a compact 2x3 PRESETS grid: RICOH POS, EMERALD CCD,
  WARM SNAP, INDOOR, SOFT SILVER, RICOH GRIT; active chip Kodak Yellow #FFB800,
  all Qt::NoFocus, labels fit the fixed 356 px panel
- Add shared Intensity 0-100 slider (enabled only with an active preset,
  double-click reset 100, exact numeric input and +/- nudge); presets are a
  layer over manual sliders stored as EditParams.activePreset/presetIntensity,
  repeated click toggles off, activePreset None is an instant shallow-copy
  bypass, Defringe/Chroma NR combine as max(manual, preset*intensity) + 0.25*min
- Add B / Shift+B (EN and UA и/И) hotkeys for SOFT SILVER / RICOH GRIT with
  automatic PRESETS expansion, Solo Mode support, no Space stealing and
  blocking while the numeric editor is focused; collapsed header keeps dirty
  dot, active preset badge and reset glyph; Copy/Paste, Undo, sessions, Print,
  export, Fit/1:1 ROI and legacy QSettings/session cleanup stay synchronized
- Fix render pipeline order: Chroma NR -> Defringe -> tone LUT (WB/temp/tint,
  brightness, levels, tone regions, contrast, preset soft-knee headroom and
  filmic toe/shoulder) -> colour grade -> monochrome conversion with true
  Red/Green/Cyan + Temp/Tint channel mixer before grayscale -> Clarity ->
  Sharpness; remove synthetic grain path; add post-grade preset headroom cap
- Calibrate all six recipes over 6 rounds on 31 read-only real frames (Ricoh
  GX100 JPEG/DNG and Sony DSC-F828 RGBE including all required May/June
  frames) with contact sheets and clipping/contrast/dark-chroma metrics;
  Warm Snap/Indoor/Soft Silver have no channel clipping, monochrome presets
  are exact R=G=B and legacy keys are ignored without phantom indicators
- Rewrite engine/UI/print tests for presets (engine 2057, state 651, print 219,
  touch 229, ui 784 checks); remove all retired preset traces from source,
  docs, README and spec; update docs/develop.png; Release build + RPM 1.12.0

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.11.1-1
- Fix CollapsibleSection title rendering ("LENS / SENSOR" appeared as
  "SENS OR"): header font now uses QFont::PreferVerticalHinting and minimal
  AbsoluteSpacing 0.0625 px instead of 0.3 px under inherited
  PreferFullHinting; single QPainter::drawText with kerning and TextSingleLine.
  Verified at 1920x1080: S-E, S-O and O-R gaps all 1 px (was 1/2/1 px).
- Rebuild Release and RPM; tests engine 2215, state 651, print 219, touch 229,
  ui 651; update docs/develop.png

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.11.0-1
- Fix Copy/Paste Settings and UI sync: canonical-path EditParams session store
  is the single source of truth for render, histogram, Copy/Paste, Undo, Print
  and DEVELOP controls; paste pushes Undo, writes the store, calls unified
  applyParamsToUi() (sliders, numeric labels, Crop aspect/rect, Angle, preset
  chip/Intensity, dirty dots/reset glyphs), refreshes full-res ROI/histogram and
  shows Copied/Pasted/Nothing copied toasts; frame load order is store ->
  applyParamsToUi with blockers -> dirty dots -> render/histogram; Undo
  restores image + controls; fixed entering Crop on a cropped document from
  refitting away the committed crop rectangle
- DEVELOP active slider row (click slider/name/row, subtle Kodak Yellow accent):
  +/= /Numpad+ -> +1, -/Numpad- -> -1 (Angle 0.1 deg), Shift -> +/-5 (Angle
  1.0 deg), EN/UA keys, autorepeat, 380 ms coalesced Undo, Space preserved;
  click numeric value -> fixed-width inline QLineEdit (#141414, border
  #666/#FFB800, selectAll) accepting +/-/. /, with parse+clamp, one Undo,
  render+histogram, compact text, Enter/focus-out commit, Esc cancel, global
  shortcuts including Backspace/Delete blocked while focused; canvas click
  clears active row; ? help updated
- Crop Original full-frame corners: hit-test corners before imageRect.contains
  gate with shared corners->sides->move->new-rect priority, mouse/TrackPoint
  18 px corners/14 px edges, touch 26/24 px; verified all four corners on
  landscape/portrait/rotated/straightened documents with LeftButton/buttons
  flags and grab/release
- TABLE Trash restore: DeletedPhotoEntry LIFO buffer up to 10 (canonical path,
  trashPath via QFile::moveToTrash + XDG/.Trash-$UID .trashinfo fallback by
  Path=, row, saved EditParams, wasPicked, wasSaved); Ctrl+Z / Ctrl+я restores
  last deleted JPEG/TIFF/DNG, refuses overwrite, removes paired .trashinfo,
  restores session/picks/saved JSON, inserts sorted and selects frame, updates
  counts, toast "Restored <file>"; missing trash file removes stale entry and
  shows "Cannot restore: file is no longer in Trash"; DEVELOP Ctrl+Z stays
  edit-only; toast "Moved to Trash Ctrl+Z to undo"; TIFF input recognized
- Tests: new cutting-floor-ui-tests 651 checks (active slider/inline input/
  shortcuts, copy/paste/undo/UI sync incl. Crop rect, Original corners for
  mouse+TrackPoint+touch across orientations, Trash LIFO/pick+saved/session/
  missing/overwrite/TIFF/DNG/Ukrainian Ctrl+Z/help); engine 2215, state 651,
  print 219, touch 229 all pass; Release build and RPM 1.11.0

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.10.1-1
- Verify real Canon SELPHY CP740 on USB: lsusb = 04a9:3171; selphy_print
  backend_canonselphy.c (v0.105) confirms CP-200 0x307C / CP740 0x3171;
  Gutenprint backend matches; expose verified kSupportedPrinters table and
  known legacy 04a9 SELPHY ID table in selphybackend
- udev rule fix: 99-cutting-floor-selphy.rules is numbered after
  73-seat-late.rules, so TAG+="uaccess" alone did not run the uaccess builtin
  and /dev/bus/usb/003/023 stayed root:lp without ACL. Add
  RUN{builtin}+="uaccess" for CP-200 04a9:307c, CP740 04a9:3171 and generic
  Canon 04a9 printer-class fallback; %%post reloads + triggers idVendor=04a9
  change/add and settles so already-connected printers get the ACL
- detectPrinters() lists all connected 04a9 SELPHY/printer-class devices
  (supported CP-200/CP740 and unsupported known legacy models), records exact
  libusb_open() errors (LIBUSB_ERROR_ACCESS/BUSY/NO_DEVICE code + canonical
  name + text) without treating them as "not found"; PRINTER status shows all
  devices and exact warning; Print auto-selects CP740/CP-200 Model for the
  detected supported device (also in Dry Run); printDirect uses the same
  detailed libusb error description
- tests: print suite 219 checks (adds LIBUSB_ERROR_ACCESS/NO_DEVICE/BUSY
  formatting checks); touch 229, engine 2215, state 648; rebuild RPM 1.10.1
  and verify real Refresh detection on CP740 without printing

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.10.0-1
- Add touchscreen / multitouch support with shared touchutils:
  enableTouchScroll() QScroller::TouchGesture + ScrollPerPixel,
  OvershootAlwaysOff, DragStartDistance 10 px (13 px Filmstrip),
  DecelerationFactor 0.135, DragVelocitySmoothingFactor 0.6,
  MaximumVelocity 0.65, AxisLockThreshold 0.32, Fps60, WA_AcceptTouchEvents on
  QAbstractScrollArea viewports (FOLDERS, TABLE, DEVELOP sidebar, Filmstrip,
  Print panels/profiles, combo views) and canvas/popups
- TABLE: tap select, double-tap DEVELOP, 450 ms long-press Hold Space preview
  (move cancels, release closes), two-finger pinch COLS 8/6/5/4 with
  1.25x/0.80x hysteresis and QScroller pause/resume; TouchCancel reset
- DEVELOP canvas: anchored two-finger pinch+pan, fast proxy during gesture,
  full-res ROI after TouchEnd/110 ms pause (release at Fit + malloc_trim),
  1-finger pan when zoomed, Fit swipe >=90 px (|dx|>1.5|dy|) prev/next,
  double-tap Fit<->1:1 at tapped pixel, long-press before/after; Crop touch
  handles 26/24 px hit zones, 2nd finger cancels crop drag to pinch/pan;
  mouse/TrackPoint buttons testFlag(LeftButton) path unchanged
- Sliders: QScrollArea touch arbiter classifies vertical drag -> panel scroll
  with untouched value (no Undo), horizontal or 120 ms hold -> slider,
  double-tap reset, TouchCancel restore; touch tap synthesis for headers and
  buttons without resizing UI; scrollbars 11 px, Filmstrip 13 px preserved
- Print preview drag + two-finger pinch cropZoom (Borderless Fill), Print
  scroll panels and combo lists touch scroll; ? popups close on touch tap;
  help rows document TABLE/DEVELOP touch gestures; CF_DEBUG_INPUT logs all
  touch events (pointCount, device, gestureState); zero idle timers
- Tests: new cutting-floor-touch-tests (229 checks: pinch math anchor/clamp,
  one-finger lift, swipe/slider classifiers, TouchCancel, crop TrackPoint and
  touch hit zones, QScroller wiring/properties, tap/long/pinch/scroll on
  TABLE/FOLDERS/sidebar/Filmstrip/Print, slider Undo cleanliness); print
  tests extended to 212 (cropZoom), engine 2215, state 648; IFUNC 16/48,
  idle 0.0-0.2% CPU; update docs screenshots and README touch block

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.9.2-1
- Fix TABLE contact-sheet geometry: film-slot aspect is chosen from the
  folder's decoded frames (4:3 default, 3:2 when 3:2 is the clear majority)
  so 4:3 Ricoh GX100/F828 photos fill the frame width without black side
  bars; non-matching/portrait/rotated frames sit directly on the #161616
  film body (no black backing rectangle); frame, white focus brackets and
  wax Pick ring now hug the actual imageRect (1-2 px clearance)
- Separate neighbouring frames/text: frameGap 14/12/10/8 px for COLS
  4/5/6/8 with a subtle 1 px #262626 divider in the middle; textPadX 4 px
  and per-frame clipRect for upper/lower metadata; >=8 px between frame
  number and Qt::ElideMiddle filename; CF 400 shown only for COLS 4/5
  when >=12 px clearance remains (removed for COLS 6/8); 3 px vertical air
  above/below photos; row gap 8 px #000000
- Calm realistic 35 mm perforation: body #161616, edges #2E2E2E/#2C2C2C,
  sprocket bands 16 px (15 px COLS 8), holes 8x10 px (7x9 px COLS 8),
  radius 2 px, pitch ~2.35x hole width, fill #2C2C2C with #1F1F1F outline
  (no bright highlight), still cached per width/COLS/DPR in QPixmap;
  incomplete last row still truncated with clean #2E2E2E vertical cut
- Verify on real December folder (44 Ricoh GX100 4:3 photos incl _edited):
  COLS 4/5/6/8, Color/BW Sheet, rotated/portrait frame, no black bars, no
  text overlap; preserve Print/SELPHY, DNG/libraw_r, DEVELOP, Clarity, EV,
  Kodak #FFB800, Hold Space, R/К, Backspace, ?-help, IFUNC 16/48, idle
  0.0-0.2% CPU, malloc_trim and 1.9.1/2.0 features; tests 2215/648/207

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 2.0-1
- Add Print module (Ctrl+P / bold Overwrite-styled Print button left of ? on
  TABLE, Qt::NoFocus) for Canon SELPHY CP-200 (04a9:307c) and CP740
  (04a9:3171): embedded libusb-1.0 backend implementing the verified legacy
  selphy_print canonselphy protocol (12-byte init, 3 x 12-byte plane headers
  + native planar CMY payload; usblp detach/claim/reattach, status polling,
  paper/ribbon/cover/timeout/Paper-ID error dialogs), optional CUPS/lp
  fallback (lpstat/lp) and Dry Run PNG/verified RAW spool export; libusb
  context exists only during Refresh/Print and is released on return
- Add Print dialog (black #000000, right PRINT/CALIBRATE tabs): 70% canvas
  preview with Borderless Fill drag + dashed safe-area/bleed overlay, Fit
  with Border white frame, Apply Calibration, Soft Proof (Paper Sim) and
  Target Preview toggles; full-resolution Cutting Floor render (DNG/libraw_r,
  presets, Clarity, Defringe, Chroma NR, Sharpness, Crop, Rotate, EV) before
  printing; media P 1872x1248 design canvas and L 1456x1100; copies 1-99;
  printer auto-detect/Refresh, model/backend/CUPS queue selection and status
- Add PrintProfile store: atomic tmp->rename JSON at
  ~/.config/cutting-floor/print_profiles.json + print_profiles/ ICC copies,
  key printerModel+backend+mediaName (+ serial/note), tone (density, gamma,
  black lift, highlight roll-off, contrast, saturation), global/shadows/
  highlights C-R / M-G / Y-B balance (-30..30), optional lcms2 ICC with
  perceptual/relative intent + BPC; New/Duplicate/Rename/Delete/Reset and
  single-file Export/Import with embedded ICC; auto-select per printer/backend
- Add 1-sheet calibration targets (1872x1248 PNG, 300 dpi): Photo Sweep 3x3
  / 4x3 (A1..C3/A1..C4) around active profile with axis/step choices,
  Neutral & Color Reference (16-step gray 0..100%, 8 skin tones, RGBCMY
  100/60/30%, sharpness/text, B&W gradient, footer) and Gray Cast Matrix
  3x3 (A1..C3); targets bypass the active profile by default (no double
  correction), optional Verify current profile applies it once; Pick winning
  tile auto-applies/persists the selected candidate; 1-sheet workflow memo
  and ? FAQ popup; soft proof is preview-only and never sent to the printer
- Parametric calibration via 1D LUTs + 3-zone gray balance row kernel marked
  CF_PRINT_SIMD target_clones("default", "arch=x86-64-v3") (now 16 IFUNC
  families / 48 clones, zero AVX-512, zero non-v3 AVX); CUPS/lp fallback
  optional; Dry Run validates UI + engine; no USB context or large buffers
  retained after dialog close (malloc_trim(0))
- Packaging: BuildRequires libusb1-devel, lcms2-devel; Requires libusb1,
  lcms2, systemd-udev; Recommends cups, gutenprint-cups; install
  /usr/lib/udev/rules.d/99-cutting-floor-selphy.rules (uaccess for 04a9:307c
  and 04a9:3171) with safe udevadm reload in %post/%postun; selphy_print /
  Gutenprint attribution in source and README
- Tests: engine 2215 checks, state 648 checks, new print suite 207 checks
  (profile JSON/store, pick-tile, export/import ICC, LUT/3-zone balance, soft
  proof, lcms2 valid/invalid ICC, all calibration targets size/codes/bypass/
  verify, layout compose, Dry Run RAW sizes 6,682,416 B P / 4,804,848 B L,
  headers, CP-200/CP740, no-printer error); update docs screenshots; bump 2.0

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.9.1-1
- Redraw TABLE 35 mm film strips for clear first-glance visibility on the
  pure #000000 table: 7 px gap between strips; #161616 film body; crisp 1 px
  edges (#424242 top, #3C3C3C bottom, #3E3E3E sides); separate sprocket bands
  15/14/13/11 px for COLS 4/5/6/8 with rounded #484848 9-11x8 px holes (6-8
  per frame, #2A2A2A border, #5A5A5A highlight); 17 px upper metadata
  (#F0F0F0 numbers, #D6D6D6 names, white/red dots, DNG badge) and 17 px lower
  metadata (Kodak #FFB800 camera, #C8C8C8 ISO/EXIF, #AEAEAE CF 400)
- Add 6 px #161616 inter-frame bridges, subtle 1 px #262626 dividers clear
  of perforations, #2A2A2A photo frames, and clean vertical #3E3E3E cut for
  incomplete last rows (black table to the right, no empty holes)
- Cache the sprocket band as a small DPR-aware QPixmap keyed by strip width /
  COLS / devicePixelRatio (invalidated only when those change) and blit via
  drawPixmap per visible row; preserve Pick rings, white focus brackets,
  Hold Space, 60 FPS scroll and idle 0.0-0.2% CPU
- Verified COLS 4/5/6/8, Color/BW Sheet, picks/edited/saved dots, incomplete
  rows and 1920x1080 row counts (COLS 5/6 => 3/4 full rows, >=3 required);
  tests: 2204 engine / 648 state checks; preserve DNG/libraw_r, Clarity, EV,
  IFUNC 15/45, malloc_trim and all 1.3-1.9 features; bump to 1.9.1

* Wed Dec 30 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.9-1
- Fix LENS / SENSOR header letter-spacing (0.3 px, explicit Noto Sans/DejaVu
  Sans, kerning on) so SENSOR no longer reads as "SENS OR"
- Fix Crop dragging on ThinkPad TrackPoint and mixed Wayland pointer events:
  explicit m_cropButtonDown/m_draggingCrop state (buttons().testFlag), no
  event->button()/device filtering, 14 px corner and 12 px edge hit zones,
  safe focus/grab/ungrab/leave/touch-cancel handling, canvas guarded from
  frameless window edge-resize interception, optional CF_DEBUG_INPUT=1 logs
- Copy/Paste Settings + Undo: Ctrl+Shift+C / Ctrl+Shift+V (also Ukrainian
  layout с/С and м/М, physical C/V), default Copy excludes crop/rotate/straighten,
  explicit "Copy Settings (With Crop & Rotate)" keeps geometry, "Paste
  Settings (No Crop)" preserves target geometry; paste pushes Undo, updates
  params/sessions/sliders/dots/render/histogram
- Session persistence: canonical-path live QHash edit store updated on every
  edit, restored on frame/folder/table round-trips, Reset All remains
  undoable; white edited dots in TABLE and Filmstrip; robust lazy filmstrip
  thumbnail refresh
- JPEG quality default 100 across Quick Save, Export As, engine fallbacks and
  Save Copy; one-time QSettings migration jpegQualityMigratedV19 upgrades
  absent/old 92 to 100 while preserving pre-existing custom values
- DNG RAW (.dng) support via thread-safe libraw_r: folder scan, CLI/UI,
  DNG kept alongside JPG, TABLE/Filmstrip DNG badges, embedded JPEG thumb
  fast path + half-size fallback, half-size Develop proxy, full-res only
  active frame/export, all EXIF orientations mapped correctly, Exiv2 + LibRaw
  metadata fallback, read-only Overwrite disabled with tooltip "RAW files are
  read-only — saves as JPEG", Save Copy/Export writes name_edited.jpg q100,
  metadata preserved; packaging BuildRequires LibRaw-devel / Requires LibRaw,
  desktop MIME image/x-adobe-dng
- Tests: 2204 engine checks (+145: DNG decode full/half/preview/thumb/
  orientation 1..8/preview-too-small fallback/EXIF/export/read-only overwrite
  protection, DNG suffix),
  648 state checks (+6: DNG scanner suffix/counts); preserve 1.6-1.8
  performance/IFUNC/idle 0%; update README/spec/screenshots; bump to 1.9

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.8-1
- Unified full-width DEVELOP bottom dock: QUICK SAVE · JPEG (native
  transparent left section, 356 px, padding 12/8, spacing 6, wider buttons)
  and Filmstrip share one #0A0A0A background, continuous 1 px #222222 top
  divider and full-height 1 px #1E1E1E vertical divider; symmetric 7 px
  filmstrip margins; 13 px horizontal scrollbar with 9 px rounded handle
  (#484848 / #6A6A6A hover / #8A8A8A pressed, #0C0C0C track) and dynamic
  119 px dock height at 1080p without clipping labels/frames
- Saved/overwritten markers: persistent JSON ~/.local/share/cutting-floor/
  saved.json ({"version":1,"saved":[{"path":...,"state":"saved|overwritten"}]},
  180 ms single-shot debounce + atomic QSaveFile); #E03A32 dot beside TABLE
  filename and on Filmstrip thumb, distinct from white edited dot and pick
  ring, with Saved/Overwritten tooltips; cleared on delete and pruned when
  files disappear
- Ukrainian layout rotation: R/К -> +90°, Shift+R/Shift+К -> -90° on TABLE,
  Hold Space Quick Look and DEVELOP (Latin K untouched); tooltips/help updated
- Backspace on TABLE (and safely from Hold Space) moves the frame + source
  to Trash via a dark Confirm dialog (Enter confirms, Esc cancels); updates
  counts/focus to next/previous frame and clears picks/saved/thumb caches
- Kodak yellow #FFB800 camera model (TABLE rebate, hover status, Quick Look
  and DEVELOP header) with neutral grey separators/other EXIF; EV from
  ExposureBiasValue (-0.3 EV / +0.7 EV / 0.0 EV) after focal length and in
  Quick Look when present; normal-weight #D2D2D2 DEVELOP filename with
  #2A2A2A divider
- Circular ? help buttons (Qt::NoFocus) left of TABLE counts and DEVELOP Fit
  with lightweight dark Qt::Popup FAQ/shortcut cards closing on Esc/outside
- Clarity (-100..+100, default 0) in LIGHT after Shadows: luminance-only
  2-pass separable box blur (O(1) sliding sums, radius ~1.7% of long side
  capped 256, midtone bell weight, equal RGB delta), preallocated thread-local
  scratch, CF_HOT_SIMD default/v3 clones, exact ROI halo parity, included in
  Undo/copy-paste/reset/export; 0 is a strict fast path
- Tests: 2059 engine checks / 642 state checks (Clarity, EV rational parsing,
  SavedStore persistence/atomic/malformed/pruning, export and ROI parity);
  preserve 1.7.3 Sharpness, 1.7.2 layout, 1.7.1 full-res zoom/IFUNC/idle 0%;
  update README/spec/screenshots and bump version to 1.8

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.7.3-1
- Add Sharpness (0..100) slider in DEVELOP -> LENS / SENSOR with luminance
  unsharp mask (3x3 Gaussian luma blur, equal RGB delta preserves hue,
  strength 0..1.75) as CF_HOT_SIMD row kernel; works in colour and monochrome,
  export, live previews, copy/paste and ROI path with exact halo parity
- Remove redundant folder-name chip right of the DEVELOP tab (TABLE tab
  already provides folder navigation); keep filename/EXIF/zoom in header
- Ensure section title reads LENS / SENSOR (single word SENSOR)
- Tests: 1902 engine checks (+29: sharpness edge/flat/color/monochrome/ROI
  parity/perf); preserve 1.7.2 layout and 1.7.1 full-res zoom; bump 1.7.3

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.7.2-1
- Fix clipped DEVELOP bottom panel: compute Filmstrip height dynamically from
  thumbnail+label metrics (95 px item), 5 px horizontal scrollbar and 6 px
  bottom padding; sync QUICK SAVE footer to the exact same 107 px height and
  align both at y=window-10 on 1080p (no flush-to-edge strip)
- Replace the separate quick QSlider with the real QListView horizontal
  scrollbar (Qt::ScrollBarAsNeeded, 5 px, track #0A0A0A, handle #484848,
  hover #6A6A6A); labels, white active frame and scrollbar stay fully visible
- Keep MainWindow scaled by giving the left controls QScrollArea a compact
  minimumSizeHint (all 7 sections expanded: window minimumSizeHint 1251x403,
  never >1080); verify maximize uses availableGeometry with left/bottom struts
- Preserve 1.7.1 honest zoom/full-res ROI, IFUNC clones, idle 0% CPU and
  malloc_trim; bump version to 1.7.2

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.7.1-1
- Honest DEVELOP zoom: percentages and 1:1 are relative to real oriented,
  cropped/rotated original dimensions (physical screen pixels via
  devicePixelRatio) instead of the 1920 px proxy
- Add lazy active-frame full-resolution geometry buffer + viewport ROI colour
  render using the existing optimized pipeline; spatial-filter halos and
  preset rendering are pixel-identical to the full-frame result
- Proxy preview stays instant during slider drags/Fit; an 80 ms single-shot
  debounce renders the sharp ROI (~90-110 ms total on 10 MP), 1:1 decode+ROI
  swap ~70-90 ms; crop/rotate/straighten rebuild geometry in the background
- Hard memory control: fixed 4 MB glibc mmap threshold returns large buffers
  immediately; activeFullRes/ROI dropped on Fit/frame/TABLE with malloc_trim;
  no full-res buffers for neighbours; engine ROI parity tests added (1873
  total checks); idle remains 0% with zero periodic timers
- Proxy quality: JPEG DCT source >= 1.5x target (and >= 2048 px for image
  proxies) before SmoothTransformation downsample; non-JPEG proxies decode
  full then smooth-scale; FasterTransformation remains unused
- Verify Hold-Space Quick Look 1920 px smooth preview; bump version to 1.7.1

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.7.0-1
- Add lightweight event-driven CollapsibleSection widget (no animations, no
  timers): 29 px header, ▾/▸ indicator, #1C1C1C divider, right-side quick
  actions, dirty dot, subtle per-section reset, opaque pure-black painting
- Reorganise DEVELOP left panel into seven sections: LIGHT, LEVELS (Auto in
  header; Pick Black/Pick White inside), WHITE BALANCE (Auto WB; Pick Gray),
  COLOR, CROP & ROTATE (header -90°/+90°, ratio/Crop/Level/Angle, contextual
  Apply/Cancel/Reset row), LENS / SENSOR and PRESETS; HISTOGRAM and QUICK
  SAVE remain pinned; fixed 356 px panel width prevents canvas jumps
- Add PRESETS container with compact preset card: collapsible header with
  separate pill toggle, automatic expand/collapse on enable/disable, active
  badge + dot on collapsed PRESETS, preset-level reset and editable parameters
- Persist section expansion and Solo Mode in QSettings; add header context
  menu with Solo Mode, Expand All, Collapse All and Reset Layout
- Hotkeys: C expands CROP & ROTATE and scrolls to it; B expands PRESETS
  and scrolls the active preset controls into view; frame switches preserve
  section state. Section headers/buttons/toggle use Qt::NoFocus so Space
  (before/after) always keeps working after clicking the accordion
- Fix Pick Gray label/case, add 10 px pure-black Fit padding on the canvas,
  rename TABLE ROWS to COLS, update README/screenshots
- Preserve 1.6 optimisations: LTO, IFUNC default+x86-64-v3 clones, adaptive
  caches, lazy pages, malloc_trim and zero periodic idle timers; bump version
  to 1.7.0

* Tue Dec 29 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.6.0-1
- Compiler/runtime: Release LTO, -fno-semantic-interposition, function/data
  sections + gc-sections, --as-needed, -O3; portable IFUNC target_clones
  ("default" + "arch=x86-64-v3") for coarse hot colour/monochrome/chroma/
  defringe/histogram loops; no -march=native or global -mavx*, no AVX-512
- Image pipeline: cache-friendly row streaming, combined LUTs, packed RGB
  stores, faster monochrome tone rendering, exact Cb/Cr ring-buffer chroma NR
  and branchless defringe, faster histogram; bit-exact output on benchmark
- Memory/I/O: RAM-adaptive proxy/thumbnail/preview caches, compact RGB888 +
  Grayscale8 thumbnail storage, QImageReader allocation limit, bounded
  QPixmapCache, single-open libjpeg-turbo DCT decode with embedded EXIF
  orientation parsing, FrameCache move/probe optimisation
- Startup/UI: lazy TABLE/DEVELOP page construction, deferred QFileSystemModel
  home scan, no proxy decode in TABLE, partial contact-sheet row/focus/pick
  repaints, cached Quick Look backdrop without repainting film under overlay,
  cached fitted canvas backdrop, 16 ms coalesced slider renders, background
  thumbnail/preload pausing when hidden or inactive, idle single-shot
  malloc_trim(0), 4-6 thread I/O pool with 15 s idle expiry
- Tests: 1817 engine checks + 524 state checks; bump version to 1.6.0

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.5.0-1
- Add quick horizontal scroll slider below the DEVELOP filmstrip, synced
  with smooth pixel scrolling
- Add compact Long edge Original / 2048 px / 1600 px presets to Export As
  (smooth downscale, never upscales; 2048 px added to resolution list)
- Add Copy Settings (No Crop) and Paste Settings (No Crop) to filmstrip and
  TABLE context menus, preserving each photo's crop and rotation
- Allow direct R / Shift+R quarter-turn rotation on TABLE and while holding
  Space in Quick Look; rotated thumbnails, overlay and DEVELOP session agree
- Fix natural folder sorting so originals always precede _edited copies and
  each _edited copy stays immediately after its original
- Add Saturation, Vibrance and Cyan / Green / Red colour balance sliders for
  CCD/RGBE casts; add Defringe (local purple/green edge halo suppression) and
  Chroma NR (YCbCr Cb/Cr soft blur keeping luma and luminance grain sharp)
- Add engine tests for colour controls, defringe, chroma denoise and _edited
  sorting; bump version to 1.5.0, update README/spec/screenshots

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.4.0-1
- Add hold-Space Quick Look preview overlay on TABLE: instant cached-thumbnail
  first frame, background DCT-scaled 1920 px fade-in with neighbour prefetch,
  BW Sheet support, auto-repeat guard, focus/deactivate/Esc cancellation
- Navigate Left/Right/Up/Down, toggle Pick with P and open Develop with
  Enter/D while holding Space; show frame info, EXIF, wax ring and PICK badge
- Improve TABLE film strip readability: 10-12 px medium/demi-bold monospace
  labels, brighter frame numbers, filenames, camera/ISO rebate and status bar,
  taller film bands clear of sprocket perforations, compact 8-row rebate
- Raise contrast of TABLE side panel counts/hint and update hotkey hint with
  Hold Space: Preview; toolbar buttons no longer steal Space focus
- Bump version to 1.4.0, update README/spec/screenshots

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.3.0-1
- Add two-tab architecture: TABLE (contact sheet) and DEVELOP (editor)
- Add virtualised 35 mm film contact sheet widget: continuous strips with
  sprocket perforations, frame numbers, rebate text (camera / ISO), aspect-true
  frames, deterministic red wax-pencil picks, focus brackets, edited dots,
  Color / BW Sheet view, All / Picks filter and 4/5/6/8 frames per strip
- Move FOLDERS to TABLE with a full-height tree, folder info block, Clear Picks
  confirmation and cancellable background folder scans (natural sorting)
- Persist picks in ~/.local/share/cutting-floor/picks.json (atomic JSON)
- Sync picks/selection between TABLE, DEVELOP and filmstrip (P, red PICK badge
  and wax dots); G/Esc -> TABLE, D/Enter/double-click -> DEVELOP
- Background DCT-scaled thumbnails + EXIF summaries with LRU cache for TABLE
- DEVELOP: remove FOLDERS block, give controls more vertical room

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.2.0-1
- Remember per-photo edit sessions (parameters + undo history) when navigating
  between photos or folders, even without saving
- Update filmstrip thumbnails live to reflect edits; overrides survive switches
- Add filmstrip context menu: Copy Settings, Paste Settings, Save Copy, Remove
  Photo (keep source) and Delete Photo + Source File (to Trash, confirmed)
- Backspace / Delete during editing opens the photo actions menu for the
  current photo, anchored above its thumbnail
- Multi-selection in the filmstrip (Ctrl/Shift-click, Ctrl+A) with batch
  Save Copy for all selected photos via the context menu

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.1.0-1
- Add Highlights and Shadows tone controls (colour and monochrome B&W pipelines)
- Add horizon Level tool: draw a line on the photo to straighten it within frame
- Add Export As dialog: JPEG/PNG/WebP/TIFF, long-edge resize, quality or PNG
  compression, optional target file-size fitting with automatic quality search
- Frameless window with custom minimize/maximize/close controls, drag areas and
  edge resizing via system move/resize
- Switch to a dark graphite theme with larger, higher-contrast typography
- Make Pick Black / Pick White eyedropper buttons explicit in the Levels row
- Require qt6-qtimageformats for WebP/TIFF export

* Mon Dec 28 2026 nerd771 <327482679+nerd771@users.noreply.github.com> - 1.0.0-1
- Initial release of Cutting Floor 1.0.0
