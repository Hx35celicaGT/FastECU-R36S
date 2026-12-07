# RAM Hole Tool - free-RAM test on the R36S (Qt 5, C++11) and the PC (Qt 5 or 6)
# PC:    mkdir -p build && cd build && qmake ../ramholetool.pro && make -j$(nproc)
# R36S:  same in the chroot (see RamHoleTool-Steps)
QT += core gui widgets
CONFIG += c++11 warn_on
TARGET = ramholetool
TEMPLATE = app
SOURCES += main.cpp rh_core.cpp rh_link.cpp rh_engine.cpp rh_window.cpp
HEADERS += rh_core.h rh_link.h rh_engine.h rh_window.h
