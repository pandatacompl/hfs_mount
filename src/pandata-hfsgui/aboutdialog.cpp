#include "aboutdialog.h"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSplitter>
#include <QTextCodec>
#include <QVBoxLayout>

#include "hfscore/version.h"
#include "logger.h"

namespace {

const char kCompany[] = "Pandata Sp. z o.o.";
const char kEmail[] = "info@pandata.com.pl";

struct LicenseEntry
{
    const char *title;    // list entry
    const char *resource; // :/licenses/...
};

// Same set as the installer's licenses\ folder (build.ps1, installer/THIRD_PARTY.txt).
const LicenseEntry kLicenses[] = {
    {"Overview (third-party components)", ":/licenses/THIRD_PARTY.txt"},
    {"Pandata HFS Mount — GNU GPL v3", ":/licenses/pandata-hfsmount-LICENSE.txt"},
    {"WinFsp 2.2 — GPLv3 with FLOSS exception", ":/licenses/WinFsp-License.txt"},
    {"Qt 5.14.2 — GNU LGPL v3 / GPL v3", ":/licenses/Qt-LICENSE.txt"},
    {"zlib — zlib license", ":/licenses/zlib-LICENSE.txt"},
    {"LZFSE / LZVN (Apple) — BSD 3-clause", ":/licenses/lzfse-LICENSE.txt"},
    {"bzip2 1.0.8 — BSD-style", ":/licenses/bzip2-LICENSE.txt"},
    {"GCC runtime — Runtime Library Exception", ":/licenses/gcc-COPYING.RUNTIME.txt"},
    {"GCC runtime — GNU GPL v3", ":/licenses/gcc-COPYING3.txt"},
    {"winpthreads — MIT / ZPL 2.1", ":/licenses/winpthreads-COPYING.txt"},
    {"MinGW-w64 runtime", ":/licenses/mingw-w64-runtime-COPYING.txt"},
};

QString readResource(const char *path)
{
    QFile f(QString::fromLatin1(path));
    if (!f.open(QIODevice::ReadOnly))
        return QStringLiteral("(license text not found: %1)").arg(QString::fromLatin1(path));
    // UTF-8, or Windows-1252 for older texts (Qt's LICENSE has a cp1252 apostrophe)
    const QByteArray data = f.readAll();
    QTextCodec::ConverterState state;
    const QString utf8 = QTextCodec::codecForName("UTF-8")->toUnicode(data.constData(), data.size(), &state);
    if (state.invalidChars == 0)
        return utf8;
    if (QTextCodec *cp = QTextCodec::codecForName("Windows-1252"))
        return cp->toUnicode(data);
    return QString::fromLatin1(data);
}

} // namespace

void showAboutDialog(QWidget *parent)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(QStringLiteral("About Pandata HFS Mount"));
    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(18, 16, 18, 14);
    lay->setSpacing(10);

    auto *head = new QHBoxLayout;
    head->setSpacing(14);
    auto *logo = new QLabel;
    logo->setPixmap(QIcon(QStringLiteral(":/icon/icon_128.png")).pixmap(72, 72));
    head->addWidget(logo, 0, Qt::AlignTop);
    auto *headText = new QVBoxLayout;
    auto *title = new QLabel(QStringLiteral("Pandata HFS Mount"));
    title->setObjectName(QStringLiteral("aboutTitle"));
    headText->addWidget(title);
    headText->addWidget(new QLabel(QStringLiteral("Version " PANDATA_HFSMOUNT_VERSION_STR)));
    headText->addStretch(1);
    head->addLayout(headText, 1);
    lay->addLayout(head);

    auto *card = new QWidget;
    card->setObjectName(QStringLiteral("aboutCard"));
    card->setAttribute(Qt::WA_StyledBackground);
    auto *cl = new QVBoxLayout(card);
    cl->setContentsMargins(14, 12, 14, 12);
    auto *text = new QLabel(
        QStringLiteral("Reads and writes HFS+ / HFSX (Mac OS Extended) volumes on Windows through "
                       "WinFsp. Writes go through the volume journal; a dirty journal means "
                       "read-only until it is explicitly replayed.<br><br>"
                       "Developed by <b>%1</b><br>"
                       "Contact: <a href=\"mailto:%2\">%2</a><br><br>"
                       "Copyright &copy; 2026 %1<br>"
                       "Free software under the GNU General Public License, version 3 or later, "
                       "without any warranty. Source code is offered where the program is "
                       "downloaded: <a href=\"https://www.pandata.com.pl\">www.pandata.com.pl</a>.<br><br>"
                       "WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos<br>"
                       "<a href=\"https://github.com/winfsp/winfsp\">https://github.com/winfsp/winfsp</a><br><br>"
                       "Licenses of this program and of third-party components: "
                       "see <b>Help &rarr; Licenses</b>.")
            .arg(QString::fromUtf8(kCompany), QString::fromLatin1(kEmail)));
    text->setTextFormat(Qt::RichText);
    text->setWordWrap(true);
    text->setOpenExternalLinks(true);
    text->setTextInteractionFlags(Qt::TextBrowserInteraction);
    cl->addWidget(text);
    lay->addWidget(card);

    auto *log = new QLabel(QStringLiteral("Log: %1").arg(Logger::instance().filePath().toHtmlEscaped()));
    log->setWordWrap(true);
    log->setTextInteractionFlags(Qt::TextSelectableByMouse);
    log->setStyleSheet(QStringLiteral("color: #5f8476;"));
    lay->addWidget(log);

    auto *bb = new QDialogButtonBox(QDialogButtonBox::Close);
    QPushButton *lic = bb->addButton(QStringLiteral("Licenses…"), QDialogButtonBox::ActionRole);
    QObject::connect(lic, &QPushButton::clicked, &dlg, [&dlg] { showLicensesDialog(&dlg); });
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(bb);
    dlg.resize(480, dlg.sizeHint().height());
    dlg.exec();
}

void showLicensesDialog(QWidget *parent)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(QStringLiteral("Licenses"));
    auto *lay = new QVBoxLayout(&dlg);
    lay->setContentsMargins(14, 12, 14, 12);
    auto *intro = new QLabel(QStringLiteral("Pandata HFS Mount \u00a9 %1 contains or uses the following "
                                            "third-party software. Select a component to read its license.")
                                 .arg(QString::fromUtf8(kCompany)));
    intro->setWordWrap(true);
    lay->addWidget(intro);

    auto *list = new QListWidget;
    for (const LicenseEntry &e : kLicenses)
        list->addItem(QString::fromUtf8(e.title));
    auto *view = new QPlainTextEdit;
    view->setObjectName(QStringLiteral("licenseText"));
    view->setReadOnly(true);
    view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    QObject::connect(list, &QListWidget::currentRowChanged, view, [view](int row) {
        if (row >= 0 && row < int(sizeof kLicenses / sizeof kLicenses[0]))
            view->setPlainText(readResource(kLicenses[row].resource));
    });
    auto *split = new QSplitter(Qt::Horizontal);
    split->addWidget(list);
    split->addWidget(view);
    split->setStretchFactor(1, 1);
    split->setSizes({300, 600});
    lay->addWidget(split, 1);

    auto *bb = new QDialogButtonBox(QDialogButtonBox::Close);
    QPushButton *qt = bb->addButton(QStringLiteral("About Qt"), QDialogButtonBox::ActionRole);
    QObject::connect(qt, &QPushButton::clicked, &dlg, [] { QApplication::aboutQt(); });
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(bb);
    list->setCurrentRow(0);
    dlg.resize(960, 620);
    dlg.exec();
}
