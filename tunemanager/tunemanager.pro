# Tune Manager - car projects for FastECU (PC, R36S, Windows later)
# Build:  mkdir -p build && cd build && qmake ../tunemanager.pro && make -j$(nproc)

QT += core gui widgets xml
CONFIG += c++17
TARGET = tunemanager
TEMPLATE = app

SOURCES += main.cpp tm_core.cpp tm_window.cpp tm_transfer.cpp tm_zip.cpp tm_settings.cpp tm_report.cpp tm_usb.cpp
HEADERS += tm_core.h tm_window.h tm_transfer.h tm_zip.h tm_settings.h tm_report.h tm_usb.h
LIBS += -lz        # zip (Send zip / Receive zip)
