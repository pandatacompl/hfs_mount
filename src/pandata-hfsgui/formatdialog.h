#pragma once
// "Format partition as HFS+" (stage 8a in the GUI). Runs `pandata-hfsmount format` - first as a dry
// run (what will be destroyed, layout of the new volume), then for real with --yes and the
// typed confirmation (diskNpM), so every safety check of the CLI applies here too.
#include <QDialog>

#include "devices.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QRadioButton;
class ToolRun;

class FormatDialog : public QDialog
{
    Q_OBJECT
public:
    FormatDialog(const SourceInfo &s, const PartRow &r, const QString &owner, QWidget *parent);
    bool formatted() const { return m_formatted; }

protected:
    void reject() override;

private:
    QStringList baseArgs() const;
    QString confirmText() const; // diskNpM; empty for images
    void runCheck();
    void runFormat();
    void updateState();

    SourceInfo m_src;
    PartRow    m_row;
    QString    m_owner;
    QLineEdit *m_name;
    QRadioButton *m_hfsPlus, *m_hfsx;
    QCheckBox *m_journal, *m_setType, *m_force, *m_imageConfirm;
    QComboBox *m_block;
    QPlainTextEdit *m_out;
    QLabel *m_status, *m_confirmLabel;
    QLineEdit *m_confirm;
    QProgressBar *m_progress;
    QPushButton *m_checkBtn, *m_formatBtn, *m_closeBtn;
    ToolRun *m_run;
    QStringList m_checkedArgs; // args of the last successful dry run
    QStringList m_lastArgs;    // args of the last dry run
    bool m_running = false;
    bool m_isFormat = false;
    bool m_formatted = false;
};
