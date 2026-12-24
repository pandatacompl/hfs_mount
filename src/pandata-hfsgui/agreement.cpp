#include "agreement.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>

#include "hfscore/version.h"
#include "logger.h"

namespace {

// The program version the terms were accepted for: every new version asks again.
const char kKey[] = "agreement/acceptedVersion";

const char kText[] =
    "<b>Experimental software - use at your own risk</b><br><br>"
    "This program writes directly to disks and may damage or destroy data. "
    "Back up your data first.<br><br>"
    "By pressing <b>I accept</b> you confirm that you use the program at your own risk and take "
    "responsibility for the consequences. To the extent permitted by applicable law, "
    "Pandata Sp. z o.o. gives no warranty and accepts no liability for data loss or other damage "
    "(see also GNU GPL v3, sections 15-16).";

} // namespace

bool ensureAgreementAccepted()
{
    const QString version = QStringLiteral(PANDATA_HFSMOUNT_VERSION_STR);
    QSettings st;
    if (st.value(QLatin1String(kKey)).toString() == version)
        return true;

    QDialog dlg;
    dlg.setObjectName(QStringLiteral("agreementDialog"));
    dlg.setWindowTitle(QStringLiteral("Pandata HFS Mount"));
    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(18, 16, 18, 14);
    lay->setSpacing(14);
    auto *text = new QLabel(QString::fromLatin1(kText));
    text->setTextFormat(Qt::RichText);
    text->setWordWrap(true);
    lay->addWidget(text);

    auto *bb = new QDialogButtonBox;
    bb->addButton(QStringLiteral("I accept"), QDialogButtonBox::AcceptRole)->setAutoDefault(false);
    QPushButton *exit = bb->addButton(QStringLiteral("Exit"), QDialogButtonBox::RejectRole);
    exit->setDefault(true); // Enter must not accept by accident
    QObject::connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(bb);
    dlg.setFixedWidth(480);
    dlg.adjustSize();

    if (dlg.exec() != QDialog::Accepted) {
        logInfo(QStringLiteral("agreement"), QStringLiteral("not accepted, exiting"));
        return false;
    }
    st.setValue(QLatin1String(kKey), version);
    logInfo(QStringLiteral("agreement"), QStringLiteral("accepted (version %1)").arg(version));
    return true;
}
