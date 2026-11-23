#pragma once

#include <QWidget>
#include <QDialog>
#include <QImage>
#include <QFileSystemWatcher>
#include <QTimer>
#include "tm_core.h"

class QLabel;
class QListWidget;
class QPushButton;
class QLineEdit;
class QComboBox;
class QRadioButton;
class QCheckBox;
class QTabWidget;
class QTreeWidget;

// Main window: car list ("None" first), details, New / Edit / Use / Open folder.
class TmWindow : public QWidget
{
    Q_OBJECT
public:
    explicit TmWindow(TmCore *core, QWidget *parent = nullptr);

private:
    TmCore *core;
    QLabel *activeLabel;
    QListWidget *carList;
    QLabel *details;
    QPushButton *editBtn, *useBtn, *folderBtn;
    QTabWidget *tabs;
    QTreeWidget *tunesList, *logsList;
    QList<QWidget *> fileButtons;     // Add / Delete / Open folder on the Tunes + Logs tabs
    QFileSystemWatcher *watcher;      // the car's roms/ + datalogs/: lists update by themselves
    QTimer *refreshTimer;
    void refreshFileLists();

    QString selectedCar() const;   // "" = None
    void refresh(const QString &select = QString());
    void showDetails();
    void newCar();
    void editCar();
    void useCar();
    void openFolder();
    QWidget *makeFileTab(QTreeWidget *&list, const QString &sub, const QString &filter);
    void fillFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void addFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void deleteFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void openInFastEcu(QTreeWidget *list);
};

// New car / Edit car
class TmCarDialog : public QDialog
{
    Q_OBJECT
public:
    TmCarDialog(TmCore *core, const QString &carName, QWidget *parent = nullptr);   // "" = new car
    QString carName() const { return name; }

private:
    TmCore *core;
    QString name;
    bool isNew;
    QList<TmProtocol> protocols;  // only the ones FastECU can select (id >= 0)

    QLineEdit *nameEdit;
    QComboBox *protocolBox, *flashBox, *logBox;
    QLabel *logProtocolLabel;
    QRadioButton *ecuflashRadio, *romraiderRadio;
    QCheckBox *ownCopyCheck;
    QLabel *defInfo;
    QListWidget *defList;
    QPushButton *addDefBtn, *remDefBtn;
    QRadioButton *loggerDefault, *loggerFromList;
    QCheckBox *loggerOwnCheck;
    QLabel *loggerInfo;
    QListWidget *loggerList;
    QPushButton *loggerAddBtn, *loggerRemBtn;
    QString loggerChosen;           // file name picked in the list
    QStringList pendingLoggers;     // own copy: files to copy in on OK
    QStringList removeLoggers;      // own copy: files to move to the Recycle-Bin on OK
    void rebuildLoggerList();
    QListWidget *romList;
    QLabel *picLabel;
    QImage picResult;             // 640x480 picture picked + cropped this time (null = keep)

    // Definitions, kept while the dialog is open, applied on OK
    QStringList rrChecked;        // RomRaider file names ticked
    QStringList removeDefs;       // own-copy files to move to the Recycle-Bin
    QList<QPair<QString, QString>> pendingDefs;   // (ECUFlash|Romraider, source path) to copy in

    void protocolChanged();
    void rebuildDefList();
    void addDefinitions();
    void removeDefinition();
    void addRoms();
    void pickPicture();
    void accept() override;
};

// Zoom + move a picture inside a 640x480 frame (the R36S screen). Result = exactly what is shown.
class TmCropView;
class TmCropDialog : public QDialog
{
    Q_OBJECT
public:
    TmCropDialog(const QImage &img, QWidget *parent = nullptr);
    QImage result() const;
private:
    TmCropView *view;
};
