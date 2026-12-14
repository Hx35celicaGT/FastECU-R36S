# ecuReader - reads learned values, trouble codes and the OBD2 freeze frame (read only).
# Run by Tune Manager for Build Tune Report / Check DTC / Learning, or by hand in a terminal.
# PC:    mkdir -p build && cd build && /usr/bin/qmake6 ../ecureader.pro && make -j$(nproc)
# R36S:  same in the chroot with qmake (Qt 5), see ecuReader-Steps.
QT -= gui
QT += core
CONFIG += c++11 console warn_on
CONFIG -= app_bundle
TARGET = ecureader
TEMPLATE = app
SOURCES += main.cpp er_link.cpp er_defs.cpp
HEADERS += er_link.h er_defs.h
