#pragma once

#include <QWidget>
#include <QDialog>
#include <QImage>
#include <QFileSystemWatcher>
#include <QTimer>
#include <functional>
#include "tm_core.h"

class QLabel;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QLineEdit;
class QComboBox;
class QRadioButton;
class QCheckBox;
class QHBoxLayout;
class QTabWidget;
class QTreeWidget;
class QPlainTextEdit;
class TmKeyboard;

// Main window: car list ("None" first), details, New / Edit / Use / Open folder.
class TmWindow : public QWidget
{
    Q_OBJECT
public:
    explicit TmWindow(TmCore *core, QWidget *parent = nullptr);
    // R36S: full screen, D-pad friendly; Use / Open in FastECU end Tune Manager (the launcher
    // script does the menu picture + name, or starts FastECU with the ROM written to openRomFile)
    void setR36s(const QString &openRomFile);
    // R36S: FastECU-R36S/fastecu-transfer.sh -> the Data Transfer button
    void setTransferScript(const QString &script);

private:
    TmCore *core;
    QLabel *activeLabel;
    QListWidget *carList;
    QLabel *details;
    QPushButton *newBtn, *editBtn, *useBtn, *folderBtn;
    QPushButton *sendZipBtn, *recvZipBtn, *transferBtn;
    QPushButton *readEcuBtn;              // Read ECU: codes / learned values (ecuReader)
    QString transferScript;
    QLabel *hintLabel;
    QHBoxLayout *btnRow;
    bool r36s = false;
    QString openRomFile;
    void finishR36s(const QString &text);     // black "Loading ..." screen, then quit
    bool eventFilter(QObject *obj, QEvent *ev) override;
    QTabWidget *tabs;
    QTreeWidget *tunesList, *logsList;
    QList<QWidget *> fileButtons;     // Add / Delete / Open folder on the Tunes + Logs tabs
    QFileSystemWatcher *watcher;      // the car's roms/ + datalogs/: lists update by themselves
    QTimer *refreshTimer;
    void refreshFileLists();

    QString selectedCar() const;   // "" = None (or an owner's name is picked)
    QString selectedOwner() const; // the owner's name line picked in the list ("" = a car / None)
    void toggleOwner(QListWidgetItem *header, int open);   // open: 1 = open, 0 = fold, -1 = the other way
    QString ownerLineText(const QString &owner, bool folded) const;
    QStringList openOwners;        // owners opened in the list (all folded when Tune Manager starts)
    void refresh(const QString &select = QString());
    void showDetails();
    void newCar();
    void editCar();
    void useCar();
    void openFolder();
    // Send zip / Receive zip (PC buttons; on the R36S inside Data Transfer)
    void sendZip();
    void receiveZip();
    bool loadZip(const QString &zip, QWidget *boxParent = nullptr);   // asks, then the car becomes the zip
    void dataTransfer();                    // R36S
    void readEcu();                         // Read ECU screen (tm_report)
    void checkIncoming();                   // zips left by the R36S drive: ask to load them
    QWidget *makeFileTab(QTreeWidget *&list, const QString &sub, const QString &filter);
    void fillFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void addFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void deleteFiles(QTreeWidget *list, const QString &sub, const QString &filter);
    void openInFastEcu(QTreeWidget *list);

    // Notes (About My Tune) - the car's about.txt
    QPlainTextEdit *notesEdit;
    QLabel *notesStatus;
    TmKeyboard *notesKeyboard;
    QPushButton *notesKbBtn;
    QString notesCar;               // car whose about.txt is in the editor ("" = none)
    QWidget *makeNotesTab();
    void loadNotes(const QString &car);
    bool saveNotes();               // false only if writing failed
    void addRevisionHeadings();     // a heading for every ROM in roms/ that has none yet
    void jumpToRom(const QString &file);
    void addNote();
    QString selectedRom() const;
protected:
    void closeEvent(QCloseEvent *e) override;
};

// New car / Edit car
class TmCarDialog : public QDialog
{
    Q_OBJECT
public:
    TmCarDialog(TmCore *core, const QString &carName, QWidget *parent = nullptr);   // "" = new car
    QString carName() const { return name; }      // "Victor/WRX" for a car with an owner
    void setOwner(const QString &owner);           // New car: start in this group

private:
    TmCore *core;
    QString name;
    bool isNew;
    QList<TmProtocol> protocols;  // only the ones FastECU can select (id >= 0)

    QLineEdit *nameEdit;
    QComboBox *ownerBox;
    QComboBox *protocolBox, *flashBox, *logBox;
    QLabel *logProtocolLabel;
    QRadioButton *ecuflashRadio, *romraiderRadio;
    QRadioButton *internalDefRadio, *ownCopyCheck;     // Internal (the unit's library) / Custom (the car's own)
    QLabel *defInfo;
    QListWidget *defList;
    QPushButton *addDefBtn, *remDefBtn;
    QRadioButton *loggerDefault, *loggerFromList;
    QRadioButton *loggerOwnCheck;                      // Custom (the car's own logger)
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
    QString ecuflashFolder;       // Custom EcuFlash: folder inside the car's definitions/ECUFlash ("" = ECUFlash)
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

// On-screen keyboard (R36S D-pad: arrows move, Enter/Y presses; PC: click or type)
class TmKeyboard : public QWidget
{
public:
    explicit TmKeyboard(QWidget *parent = nullptr);
    std::function<void(const QString &)> onKey;   // a character, or "Del", "Enter", "Done", "Space"
    QSize sizeHint() const override;
protected:
    void paintEvent(QPaintEvent *) override;
    void keyPressEvent(QKeyEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
private:
    struct Key { QString text; int row; double col; double width; };
    QList<Key> keys;
    int at = 0;
    bool shift = false;
    QRectF keyRect(const Key &k) const;
    QString shown(const Key &k) const;
    void step(int dr, int dc);
    void press(int i);
};
