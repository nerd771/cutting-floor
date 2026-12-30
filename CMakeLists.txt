cmake_minimum_required(VERSION 3.21)
project(cutting-floor VERSION 1.12.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Portable Release optimisation flags. Runtime SIMD selection lives in the
# engine (target_clones); no -march=native / -mavx* is used here so the
# single RPM remains runnable on generic x86-64 CPUs.
include(CheckIPOSupported)
check_ipo_supported(RESULT CF_IPO_SUPPORTED OUTPUT CF_IPO_ERROR LANGUAGES CXX)
if(CF_IPO_SUPPORTED)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
else()
    message(STATUS "LTO not supported by compiler: ${CF_IPO_ERROR}")
endif()
add_compile_options(
    "$<$<CONFIG:Release>:-O3>"
    "$<$<CONFIG:Release>:-fno-semantic-interposition>"
    "$<$<CONFIG:Release>:-ffunction-sections>"
    "$<$<CONFIG:Release>:-fdata-sections>"
    "$<$<CONFIG:Release>:-fno-trapping-math>"
)
add_link_options(
    "$<$<CONFIG:Release>:-Wl,--gc-sections>"
    "$<$<CONFIG:Release>:-Wl,--as-needed>"
    "$<$<CONFIG:Release>:-Wl,-O1>"
)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Widgets Concurrent Svg)
find_package(PkgConfig REQUIRED)
pkg_check_modules(EXIV2 REQUIRED IMPORTED_TARGET exiv2)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(LIBRAW REQUIRED IMPORTED_TARGET libraw_r)
pkg_check_modules(USB1 REQUIRED IMPORTED_TARGET libusb-1.0)
pkg_check_modules(LCMS2 REQUIRED IMPORTED_TARGET lcms2)

add_library(cf_engine STATIC
    src/engine/folderscanner.cpp
    src/engine/framecache.cpp
    src/engine/imageio.cpp
    src/engine/imagepipeline.cpp
    src/engine/picksstore.cpp
    src/engine/presets.cpp
    src/engine/printprofile.cpp
    src/engine/savedstore.cpp
    src/engine/selphybackend.cpp
)
target_include_directories(cf_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cf_engine PUBLIC Qt6::Core Qt6::Gui PkgConfig::EXIV2 PkgConfig::JPEG PkgConfig::LIBRAW PkgConfig::USB1 PkgConfig::LCMS2)
target_compile_options(cf_engine PRIVATE -Wall -Wextra -Wpedantic)

add_library(cf_ui STATIC
    src/mainwindow.cpp
    src/mainwindow.h
    src/engine/editparams.h
    src/engine/folderscanner.h
    src/engine/histogramdata.h
    src/engine/presets.h
    src/engine/imageio.h
    src/engine/imagepipeline.h
    src/engine/framecache.h
    src/engine/picksstore.h
    src/engine/savedstore.h
    src/ui/collapsiblesection.cpp
    src/ui/collapsiblesection.h
    src/ui/contactsheetwidget.cpp
    src/ui/contactsheetwidget.h
    src/ui/imagecanvas.cpp
    src/ui/imagecanvas.h
    src/ui/histogramwidget.cpp
    src/ui/histogramwidget.h
    src/ui/paramslider.cpp
    src/ui/paramslider.h
    src/ui/filmstrip.cpp
    src/ui/filmstrip.h
    src/ui/exportdialog.cpp
    src/ui/exportdialog.h
    src/ui/exiflabel.cpp
    src/ui/exiflabel.h
    src/ui/printdialog.cpp
    src/ui/printdialog.h
    src/ui/touchutils.cpp
    src/ui/touchutils.h
)
target_include_directories(cf_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(cf_ui PUBLIC cf_engine Qt6::Widgets Qt6::Concurrent Qt6::Svg)
target_compile_definitions(cf_ui PUBLIC CF_VERSION="${PROJECT_VERSION}")
target_compile_options(cf_ui PRIVATE -Wall -Wextra -Wpedantic)

qt_add_executable(cutting-floor
    src/main.cpp
    src/resources/resources.qrc
)
target_link_libraries(cutting-floor PRIVATE cf_ui)

include(GNUInstallDirs)
install(TARGETS cutting-floor RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES assets/cutting-floor.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES assets/cutting-floor.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES assets/cutting-floor-48.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/48x48/apps RENAME cutting-floor.png)
install(FILES assets/cutting-floor-128.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/128x128/apps RENAME cutting-floor.png)
install(FILES assets/cutting-floor-256.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps RENAME cutting-floor.png)
install(FILES packaging/99-cutting-floor-selphy.rules DESTINATION lib/udev/rules.d)

include(CTest)
if(BUILD_TESTING)
    add_executable(cutting-floor-tests tests/test_engine.cpp)
    target_include_directories(cutting-floor-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/engine)
    target_link_libraries(cutting-floor-tests PRIVATE cf_engine Qt6::Core Qt6::Gui)
    target_compile_options(cutting-floor-tests PRIVATE -Wall -Wextra)
    add_test(NAME engine COMMAND cutting-floor-tests)
    set_tests_properties(engine PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(cutting-floor-state-tests tests/test_state.cpp)
    target_include_directories(cutting-floor-state-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/engine)
    target_link_libraries(cutting-floor-state-tests PRIVATE cf_engine Qt6::Core Qt6::Gui)
    target_compile_options(cutting-floor-state-tests PRIVATE -Wall -Wextra)
    add_test(NAME state COMMAND cutting-floor-state-tests)
    set_tests_properties(state PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(cutting-floor-print-tests tests/test_print.cpp)
    target_include_directories(cutting-floor-print-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/engine)
    target_link_libraries(cutting-floor-print-tests PRIVATE cf_engine Qt6::Core Qt6::Gui)
    target_compile_options(cutting-floor-print-tests PRIVATE -Wall -Wextra)
    add_test(NAME print COMMAND cutting-floor-print-tests)
    set_tests_properties(print PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    find_package(Qt6 6.5 REQUIRED COMPONENTS Test)
    add_executable(cutting-floor-touch-tests tests/test_touch.cpp)
    target_include_directories(cutting-floor-touch-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(cutting-floor-touch-tests PRIVATE cf_ui Qt6::Test)
    target_compile_options(cutting-floor-touch-tests PRIVATE -Wall -Wextra)
    add_test(NAME touch COMMAND cutting-floor-touch-tests)
    set_tests_properties(touch PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    add_executable(cutting-floor-ui-tests tests/test_ui.cpp)
    target_include_directories(cutting-floor-ui-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(cutting-floor-ui-tests PRIVATE cf_ui Qt6::Test)
    target_compile_options(cutting-floor-ui-tests PRIVATE -Wall -Wextra)
    add_test(NAME ui COMMAND cutting-floor-ui-tests)
    set_tests_properties(ui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
