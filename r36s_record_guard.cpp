// R36S: recording guard (see r36s_record_guard.h)
// Part of FastECU-R36S (see CHANGES-R36S.md). Original FastECU: GPLv3.
#include "r36s_record_guard.h"

#include <QApplication>
#include <QDialog>
#include <QEvent>
#include <QMainWindow>
#include <QMessageBox>
#include <QPointer>
#include <QStatusBar>
#include <QTimer>

namespace {

const char *R36S_GUARD_TEXT = "Stop CSV recording to make changes";
const char *R36S_GUARD_RED = "QStatusBar { background-color: #c00000; color: white; font-weight: bold; }";

class R36sRecordGuard : public QObject
{
public:
    R36sRecordGuard(QMainWindow *mw, std::function<bool()> rec)
        : QObject(mw), mainWindow(mw), isRecording(rec)
    {
        flashTimer.setInterval(350);
        QObject::connect(&flashTimer, &QTimer::timeout, [this]() { flashStep(); });
    }

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override
    {
        if (ev->type() != QEvent::Show || !obj->isWidgetType())
            return false;
        QDialog *dlg = qobject_cast<QDialog *>(obj);
        if (!dlg || qobject_cast<QMessageBox *>(obj))
            return false;                                   // not a dialog, or a message box: open
        if (!dlg->isModal() && dlg->windowModality() == Qt::NonModal)
            return false;                                   // stays open beside the others: fine
        if (!isRecording || !isRecording())
            return false;                                   // no CSV recording: open as usual
        // Close it as soon as its own wait starts (closing it inside this Show would leave its
        // exec() waiting on a hidden window). Its code sees a Cancel.
        dlg->setWindowOpacity(0.0);                         // not seen while it closes
        QTimer::singleShot(0, dlg, [dlg]() {
            dlg->reject();
            dlg->setWindowOpacity(1.0);                     // a kept window shows normally next time
        });
        warn(dlg);
        return false;
    }

private:
    // Red flashes in the status bar of the window the button was pressed in (main window, CSV viewer)
    void warn(QDialog *dlg)
    {
        QStatusBar *target = nullptr;
        QWidget *p = dlg->parentWidget() ? dlg->parentWidget()->window() : QApplication::activeWindow();
        if (QMainWindow *w = qobject_cast<QMainWindow *>(p))
            target = w->statusBar();
        if (!target && mainWindow)
            target = mainWindow->statusBar();
        if (!target)
            return;
        if (bar && bar != target)
            stopFlash();
        if (!bar)
        {
            bar = target;
            oldStyle = bar->styleSheet();
        }
        bar->showMessage(R36S_GUARD_TEXT, 3000);
        steps = 8;                                          // 4 red flashes, about 3 s
        bar->setStyleSheet(R36S_GUARD_RED);
        flashTimer.start();                                 // pressed again: starts over, no stacking
    }

    void flashStep()
    {
        if (!bar || --steps <= 0)
        {
            stopFlash();
            return;
        }
        bar->setStyleSheet((steps % 2) ? oldStyle : QString(R36S_GUARD_RED));
    }

    void stopFlash()
    {
        flashTimer.stop();
        if (bar)
            bar->setStyleSheet(oldStyle);
        bar = nullptr;
    }

    QPointer<QMainWindow> mainWindow;
    std::function<bool()> isRecording;
    QTimer flashTimer;
    QPointer<QStatusBar> bar;
    QString oldStyle;
    int steps = 0;
};

} // namespace

void r36sRecordGuardInstall(QMainWindow *mainWindow, std::function<bool()> isRecording)
{
    qApp->installEventFilter(new R36sRecordGuard(mainWindow, isRecording));
}
