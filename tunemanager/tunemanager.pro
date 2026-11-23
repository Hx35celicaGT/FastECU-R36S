# Tune Manager - car projects for FastECU (PC, R36S, Windows later)
# Build:  mkdir -p build && cd build && qmake ../tunemanager.pro && make -j$(nproc)

QT += core gui widgets xml
CONFIG += c++17
TARGET = tunemanager
TEMPLATE = app

SOURCES += main.cpp tm_core.cpp tm_window.cpp
HEADERS += tm_core.h tm_window.h
