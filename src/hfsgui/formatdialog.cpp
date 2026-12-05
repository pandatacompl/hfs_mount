#include "formatdialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QVBoxLayout>

#include "mounts.h"

FormatDialog::FormatDialog(const SourceInfo &s, const PartRow &r, const QString &owner,
                           QWidget *parent)
    : QDialog(parent), m_src(s), m_row(r), m_owner(owner)
{
    setWindowTitle(QStringLiteral("Format as HFS+"));
    auto *lay = new QVBoxLayout(this);

    // What is going to be destroyed.
    QString info;
    if (s.kind == SourceInfo::Disk) {
        info += QStringLiteral("<b>Disk %1</b>: %2<br>").arg(s.diskNumber).arg((s.model.isEmpty() ? QStringLiteral("(no name)") : s.model).toHtmlEscaped());
        info += QStringLiteral("Serial number: <b>%1</b> &nbsp; Bus: %2 &nbsp; Disk size: <b>%3</b><br>")
                    .arg(s.serial.isEmpty() ? QStringLiteral("—") : s.serial.toHtmlEscaped(), s.bus, humanSize(s.size));
    } else {
        info += QStringLiteral("<b>Image</b>: %1<br>").arg(QFileInfo(s.path).absoluteFilePath().toHtmlEscaped());
    }
    if (r.index)
        info += QStringLiteral("<b>Partition %1</b> (%2): start %3, size <b>%4</b>, type %5%6<br>")
                    .arg(r.index)
                    .arg(s.scheme)
                    .arg(r.offset)
                    .arg(humanSize(r.length), r.typeName.toHtmlEscaped(),
                         r.partName.isEmpty() ? QString() : QStringLiteral(", name \"%1\"").arg(r.partName.toHtmlEscaped()));
    else
        info += QStringLiteral("<b>Whole image</b>, %1<br>").arg(humanSize(r.length));
    QStringList now;
    if (r.hasVolume)
        now << QStringLiteral("%1 \"%2\"").arg(r.vol.hfsx ? QStringLiteral("HFSX") : QStringLiteral("HFS+"),
                                             r.vol.name.toHtmlEscaped());
    for (const QString &w : r.winVolumes)
        now << QStringLiteral("Windows volume ") + w.toHtmlEscaped();
    info += QStringLiteral("Currently on it: %1<br>")
                .arg(now.isEmpty() ? QStringLiteral("file system not recognized (see the check below)") : now.join(QStringLiteral("; ")));
    info += QStringLiteral("<span style='color:#e11d48'><b>All data in this area will be destroyed.</b></span>");
    auto *infoLabel = new QLabel(info);
    infoLabel->setTextFormat(Qt::RichText);
    infoLabel->setWordWrap(true);
    auto *infoBox = new QGroupBox(QStringLiteral("What gets formatted"));
    (new QVBoxLayout(infoBox))->addWidget(infoLabel);
    lay->addWidget(infoBox);

    // Parameters
    auto *params = new QGroupBox(QStringLiteral("New volume"));
    auto *form = new QFormLayout(params);
    m_name = new QLineEdit(QStringLiteral("Untitled"));
    m_name->setMaxLength(255);
    form->addRow(QStringLiteral("Volume name:"), m_name);
    m_hfsPlus = new QRadioButton(QStringLiteral("HFS+ (Mac OS Extended) — case-insensitive"));
    m_hfsx = new QRadioButton(QStringLiteral("HFSX — case-sensitive"));
    m_hfsPlus->setChecked(true);
    auto *fmtBox = new QVBoxLayout;
    fmtBox->addWidget(m_hfsPlus);
    fmtBox->addWidget(m_hfsx);
    form->addRow(QStringLiteral("Format:"), fmtBox);
    m_journal = new QCheckBox(QStringLiteral("Journaled (recommended; without a journal a disk cannot be written)"));
    m_journal->setChecked(true);
    form->addRow(QString(), m_journal);
    m_block = new QComboBox;
    m_block->addItem(QStringLiteral("Auto (4096)"), 0);
    for (int b : {512, 1024, 2048, 4096, 8192, 16384, 32768, 65536})
        m_block->addItem(QString::number(b), b);
    form->addRow(QStringLiteral("Block size:"), m_block);
    form->addRow(QStringLiteral("Root owner:"), new QLabel(owner + QStringLiteral("  (the \"Owner of new files\" setting)")));
    m_setType = new QCheckBox(QStringLiteral("Change the partition type to Apple HFS (otherwise macOS will not see the volume)"));
    m_setType->setVisible(r.index && !r.hfsType);
    m_setType->setChecked(r.index && !r.hfsType);
    form->addRow(QString(), m_setType);
    m_force = new QCheckBox(QStringLiteral("Destroy the existing file system"));
    form->addRow(QString(), m_force);
    lay->addWidget(params);

    // Dry run output
    auto *checkBox = new QGroupBox(QStringLiteral("Check (nothing is written)"));
    auto *cl = new QVBoxLayout(checkBox);
    m_out = new QPlainTextEdit;
    m_out->setReadOnly(true);
    m_out->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_out->setMinimumHeight(170);
    cl->addWidget(m_out);
    m_status = new QLabel;
    m_status->setWordWrap(true);
    cl->addWidget(m_status);
    lay->addWidget(checkBox, 1);

    // Confirmation
    auto *confirmRow = new QHBoxLayout;
    m_confirmLabel = new QLabel;
    m_confirm = new QLineEdit;
    m_imageConfirm = new QCheckBox(QStringLiteral("I understand that the image contents in this area will be destroyed"));
    if (!confirmText().isEmpty()) {
        m_confirmLabel->setText(QStringLiteral("To confirm, type <b>%1</b>:").arg(confirmText()));
        confirmRow->addWidget(m_confirmLabel);
        confirmRow->addWidget(m_confirm);
        m_imageConfirm->hide();
    } else {
        confirmRow->addWidget(m_imageConfirm);
        m_confirmLabel->hide();
        m_confirm->hide();
    }
    lay->addLayout(confirmRow);
    m_progress = new QProgressBar;
    m_progress->setRange(0, 100);
    m_progress->hide();
    lay->addWidget(m_progress);

    auto *bb = new QDialogButtonBox;
    m_checkBtn = bb->addButton(QStringLiteral("Check"), QDialogButtonBox::ActionRole);
    m_formatBtn = bb->addButton(QStringLiteral("Format"), QDialogButtonBox::AcceptRole);
    m_closeBtn = bb->addButton(QStringLiteral("Close"), QDialogButtonBox::RejectRole);
    m_formatBtn->setAutoDefault(false);
    m_checkBtn->setDefault(true);
    lay->addWidget(bb);
    connect(m_checkBtn, &QPushButton::clicked, this, &FormatDialog::runCheck);
    connect(m_formatBtn, &QPushButton::clicked, this, &FormatDialog::runFormat);
    connect(m_closeBtn, &QPushButton::clicked, this, &FormatDialog::reject);

    for (QLineEdit *e : {m_name, m_confirm})
        connect(e, &QLineEdit::textChanged, this, &FormatDialog::updateState);
    for (QAbstractButton *b : std::initializer_list<QAbstractButton *>{m_hfsPlus, m_hfsx, m_journal, m_setType, m_force, m_imageConfirm})
        connect(b, &QAbstractButton::toggled, this, &FormatDialog::updateState);
    connect(m_block, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &FormatDialog::updateState);

    const QString op = QStringLiteral("format %1").arg(s.kind == SourceInfo::Disk
                                                           ? QStringLiteral("disk%1p%2").arg(s.diskNumber).arg(r.index)
                                                           : QFileInfo(s.path).fileName());
    m_run = new ToolRun(op, s.sectorSize, this);
    connect(m_run, &ToolRun::lineAdded, this, [this](const ChildLine &l) { m_out->appendPlainText(l.text); });
    connect(m_run, &ToolRun::progress, m_progress, &QProgressBar::setValue);
    connect(m_run, &ToolRun::finished, this, [this](int code) {
        m_running = false;
        if (m_isFormat) {
            m_progress->setValue(code == 0 ? 100 : m_progress->value());
            if (code == 0) {
                m_formatted = true;
                m_status->setText(QStringLiteral("<span style='color:#059669'><b>Done: the volume was created and checked.</b></span>"));
                m_checkedArgs.clear();
                QMessageBox::information(this, windowTitle(), QStringLiteral("The partition was formatted as %1, volume \"%2\" checked.")
                                                                  .arg(m_hfsx->isChecked() ? QStringLiteral("HFSX") : QStringLiteral("HFS+"), m_name->text()));
            } else {
                const QString why = explainFailure(m_run->lines());
                m_status->setText(QStringLiteral("<span style='color:#e11d48'><b>Error.</b> %1</span>").arg(why.toHtmlEscaped()));
                QMessageBox::critical(this, windowTitle(), QStringLiteral("Formatting failed.\n\n") + why);
            }
        } else if (code == 0) {
            m_checkedArgs = baseArgs();
            m_status->setText(QStringLiteral("<span style='color:#059669'>Check passed. Confirm and press \"Format\".</span>"));
        } else {
            m_checkedArgs.clear();
            QString why = explainFailure(m_run->lines());
            if (why.isEmpty())
                why = QStringLiteral("Check failed (code %1).").arg(code);
            m_status->setText(QStringLiteral("<span style='color:#e11d48'>%1</span>").arg(why.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"))));
        }
        updateState();
    });

    resize(720, 760);
    updateState();
    runCheck();
}

QString FormatDialog::confirmText() const
{
    if (m_src.kind != SourceInfo::Disk)
        return QString();
    return QStringLiteral("disk%1p%2").arg(m_src.diskNumber).arg(m_row.index);
}

QStringList FormatDialog::baseArgs() const
{
    QStringList a{QStringLiteral("format"), m_src.path};
    if (m_row.index)
        a << QStringLiteral("-p") << QString::number(m_row.index);
    a << QStringLiteral("-n") << m_name->text();
    if (m_hfsx->isChecked())
        a << QStringLiteral("--hfsx");
    if (!m_journal->isChecked())
        a << QStringLiteral("--no-journal");
    if (const int b = m_block->currentData().toInt())
        a << QStringLiteral("-b") << QString::number(b);
    a << QStringLiteral("--owner") << m_owner;
    if (m_row.index && !m_row.hfsType && m_setType->isChecked())
        a << QStringLiteral("--set-type");
    if (m_force->isChecked())
        a << QStringLiteral("--force");
    return a;
}

void FormatDialog::runCheck()
{
    if (m_running)
        return;
    if (m_name->text().trimmed().isEmpty()) {
        m_status->setText(QStringLiteral("Enter a volume name."));
        return;
    }
    m_out->clear();
    m_lastArgs = baseArgs();
    m_status->setText(QStringLiteral("Checking…"));
    m_running = true;
    m_isFormat = false;
    updateState();
    m_run->start(baseArgs());
}

void FormatDialog::runFormat()
{
    if (m_running || m_checkedArgs != baseArgs())
        return;
    QStringList a = baseArgs();
    a << QStringLiteral("--yes");
    if (!confirmText().isEmpty())
        a << QStringLiteral("--confirm") << m_confirm->text().trimmed();
    m_out->appendPlainText(QStringLiteral("\n=== formatting ==="));
    m_status->setText(QStringLiteral("Formatting… Do not disconnect the media."));
    m_progress->setValue(0);
    m_progress->show();
    m_running = true;
    m_isFormat = true;
    updateState();
    m_run->start(a);
}

void FormatDialog::updateState()
{
    const bool checked = !m_checkedArgs.isEmpty() && m_checkedArgs == baseArgs();
    const bool confirmed = confirmText().isEmpty() ? m_imageConfirm->isChecked()
                                                   : m_confirm->text().trimmed() == confirmText();
    const bool idle = !m_running;
    for (QWidget *w : std::initializer_list<QWidget *>{m_name, m_hfsPlus, m_hfsx, m_journal, m_block, m_setType, m_force, m_confirm, m_imageConfirm})
        w->setEnabled(idle && !m_formatted);
    m_checkBtn->setEnabled(idle && !m_formatted);
    m_formatBtn->setEnabled(idle && !m_formatted && checked && confirmed);
    m_closeBtn->setEnabled(idle);
    if (idle && !m_formatted && !m_lastArgs.isEmpty() && m_lastArgs != baseArgs())
        m_status->setText(QStringLiteral("Parameters changed — press \"Check\"."));
}

void FormatDialog::reject()
{
    if (m_running)
        return; // never leave a format half-way through the window
    QDialog::reject();
}
