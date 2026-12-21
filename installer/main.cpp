#include "install.hpp"
#include "steam.hpp"
#include "update.hpp"

#include <QApplication>
#include <QClipboard>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLockFile>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QStackedLayout>
#include <QTimer>
#include <QVBoxLayout>
#include <cstdio>
#include <unistd.h>

namespace {
using namespace installer;

QString payload() {
    return QCoreApplication::applicationDirPath() + "/../share/sotr-native";
}

QString installedRoot(const QString& image) {
    QDir dir = QFileInfo(image).absoluteDir();
    if (dir.dirName() != "bin" || !dir.cdUp() || !isNativeGame(dir.path())) return {};
    return dir.path();
}

bool hasCompanion(const QString& root) {
    const auto bin = root + "/bin/";
    return QFileInfo(bin + "sotr-native/run").isExecutable() && QFileInfo(bin + "sotr-native/sotr.json").isFile() &&
           QFileInfo(bin + "sotr-native.so").isFile();
}

int fail(const QString& reason) {
    std::fprintf(stderr, "%s\n", qPrintable(reason));
    return 1;
}

int headless(const QStringList& args, const QString& image) {
    const auto action = args.value(1);
    if (action == "--upgrade" && args.size() == 3) {
        const auto error = install(args.at(2), payload(), image);
        return error.isEmpty() ? 0 : fail(error);
    }
    if (args.size() != 2) return 1;
    if (action == "--decky-install") {
        const auto games = findGames();
        if (games.isEmpty()) return fail("Install the native Linux version in Steam and turn off forced Proton.");
        if (games.size() != 1) return fail("Multiple copies found. Choose a game folder in the Desktop Mode installer.");
        const auto& root = games.first();
        // A bundled plugin can be older than the companion on the SD card.
        if (hasCompanion(root) && (QFileInfo(root + "/bin/" + imageName).isExecutable() ||
                                   QFileInfo::exists(root + "/bin/sotr-native/.git"))) return 0;
        const auto error = install(root, payload(), image);
        return error.isEmpty() ? 0 : fail(error);
    }
    if (action != "--check" && action != "--apply") return 1;
    const auto root = installedRoot(image);
    const auto dir = root + "/bin/sotr-native/";
    if (root.isEmpty() || image != root + "/bin/" + imageName || !hasCompanion(root) ||
        QFileInfo(root + "/bin/sotr-native").isSymLink() || QFileInfo::exists(dir + ".git")) return 1;
    QLockFile lock(dir + ".update-lock");
    if (!lock.tryLock()) return 1;
    QFile key(payload() + "/release-public.pem");
    if (!key.open(QFile::ReadOnly)) return 1;
    if (action == "--apply") return applyUpdate(root, key.readAll());
    // Rate-limit offline failures too. Steam may start the same game several times a day.
    QSaveFile stamp(dir + ".last-check");
    if (!stamp.open(QFile::WriteOnly) || !stamp.commit()) return 1;
    return checkUpdate(root, key.readAll());
}

QLabel* label(const QString& text, const char* name = "") {
    auto* view = new QLabel;
    view->setTextFormat(Qt::PlainText);
    view->setText(text);
    view->setObjectName(name);
    view->setWordWrap(true);
    return view;
}

int showInstaller(const QString& image) {
    const QIcon icon(QCoreApplication::applicationDirPath() + "/../share/icons/hicolor/256x256/apps/sotr-native.png");
    QDialog window;
    window.setWindowIcon(icon);
    window.setWindowTitle("SOTR Native Installer");
    window.setObjectName("setup");
    window.setStyleSheet(R"(
        #setup { background: #101a20; }
        #setup QLabel { color: #eaf3f4; font-size: 16px; }
        #setup #title { font-size: 24px; font-weight: bold; }
        #setup #detail { color: #b5c9d1; }
        #setup #step { color: #7de2c0; font-size: 18px; font-weight: bold; }
        #setup QPushButton { background: #24353e; color: #eff5f7; border: 2px solid transparent;
                             border-radius: 7px; font-size: 16px; padding: 0 18px; min-height: 42px; }
        #setup QPushButton:hover { background: #324a57; }
        #setup QPushButton#primary { background: #74e1bf; color: #10252d; font-weight: bold; min-width: 90px; }
        #setup QPushButton#primary:hover { background: #abf7dd; }
        #setup QPushButton#primary:disabled { background: #30434b; color: #9aadb5; }
        #setup QPushButton:focus, #setup QListWidget:focus, #setup QLineEdit:focus { border-color: #fbc37d; }
        #setup QLineEdit, #setup QListWidget { border: 2px solid #3c535d; border-radius: 7px;
                         background: #0b1319; color: #eaf3f4; font-size: 16px; padding: 5px; }
        #setup QLineEdit { min-height: 34px; padding: 4px 12px; }
        #setup QListWidget::item { padding: 8px; }
        #setup QListWidget::item:selected { background: #21423f; color: #f1fffa; }
    )");
    auto* layout = new QVBoxLayout(&window);
    layout->setContentsMargins(28, 26, 28, 24);
    layout->setSpacing(20);
    auto* header = new QHBoxLayout;
    header->setSpacing(16);
    auto* logo = new QLabel;
    logo->setPixmap(icon.pixmap(68));
    header->addWidget(logo);
    auto* heading = new QVBoxLayout;
    heading->setSpacing(4);
    heading->addWidget(label("Shadow of the Tomb Raider", "title"));
    heading->addWidget(label("Linux graphics companion   ·   v" SOTR_VERSION, "detail"));
    header->addLayout(heading, 1);
    layout->addLayout(header);

    auto* pages = new QStackedLayout;
    layout->addLayout(pages, 1);
    auto* setup = new QWidget;
    pages->addWidget(setup);
    auto* choose = new QVBoxLayout(setup);
    choose->setContentsMargins(0, 0, 0, 0);
    choose->setSpacing(12);
    auto* location = new QHBoxLayout;
    auto* folder = label("Game folder", "step");
    location->addWidget(folder, 1);
    auto* browse = new QPushButton("Browse…");
    location->addWidget(browse);
    choose->addLayout(location);
    auto* games = new QListWidget;
    games->setAccessibleName("Native Linux game folder");
    games->setWordWrap(true);
    games->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    games->setTextElideMode(Qt::ElideMiddle);
    games->setMinimumHeight(80);
    choose->addWidget(games, 1);
    auto* info = label({}, "detail");
    choose->addWidget(info);
    auto* actions = new QHBoxLayout;
    auto* cancel = new QPushButton("Cancel");
    auto* start = new QPushButton("Install");
    start->setObjectName("primary");
    actions->addStretch();
    actions->addWidget(cancel);
    actions->addWidget(start);
    choose->addLayout(actions);

    auto* done = new QWidget;
    pages->addWidget(done);
    auto* finish = new QVBoxLayout(done);
    finish->setContentsMargins(0, 0, 0, 0);
    finish->setSpacing(14);
    finish->addWidget(label("Installed. Set your Steam launch options", "step"));
    finish->addWidget(label("Open this game in Steam → Properties → General → Launch Options. Save any existing options, then paste this line:"));
    auto* row = new QHBoxLayout;
    auto* command = new QLineEdit("./bin/sotr-native/run %command%");
    command->setReadOnly(true);
    command->setAccessibleName("Steam launch command");
    command->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    auto* copy = new QPushButton("Copy");
    copy->setObjectName("primary");
    row->addWidget(command, 1);
    row->addWidget(copy);
    finish->addLayout(row);
    auto* hint = label("Keep this window open until you paste the command.", "detail");
    finish->addWidget(hint);
    finish->addStretch();
    auto* close = new QPushButton("Close");
    finish->addWidget(close, 0, Qt::AlignRight);
    QObject::connect(close, &QPushButton::clicked, &window, &QDialog::accept);
    QObject::connect(cancel, &QPushButton::clicked, &window, &QDialog::reject);
    QObject::connect(copy, &QPushButton::clicked, [&] {
        auto* clipboard = QApplication::clipboard();
        clipboard->setText(command->text());
        if (clipboard->text() != command->text()) {
            command->setFocus();
            command->selectAll();
            hint->setText("Clipboard unavailable. Copy the selected command manually.");
            return;
        }
        copy->setText("Copied");
        hint->setText("Paste into Launch Options before closing this window.");
        QTimer::singleShot(2500, copy, [copy] { copy->setText("Copy"); });
    });
    const auto showCommand = [&] {
        pages->setCurrentWidget(done);
        copy->setDefault(true);
        copy->setFocus();
    };
    const auto select = [&] {
        auto* selected = games->currentItem();
        games->setVisible(games->count() != 0);
        start->setEnabled(selected);
        start->setText(selected && hasCompanion(selected->text()) ? "Reinstall" : "Install");
        if (!games->count()) {
            info->setText("No native Linux copy found. Mount the Steam drive and turn off forced Proton, or browse to the folder containing ShadowOfTheTombRaider.sh.");
        } else if (!selected) {
            info->setText("Select the Steam installation you want to use.");
        } else {
            info->setText("Close the game first. The companion and installer stay in the game’s bin folder. Signed updates install automatically on later launches.");
        }
    };
    QObject::connect(games, &QListWidget::currentRowChanged, select);
    const auto addGame = [&](const QString& path) {
        const auto matches = games->findItems(path, Qt::MatchExactly);
        auto* item = matches.isEmpty() ? new QListWidgetItem(path, games) : matches.first();
        item->setToolTip(path);
        return item;
    };
    QObject::connect(browse, &QPushButton::clicked, [&] {
        const auto path = QFileDialog::getExistingDirectory(&window, "Select the game folder");
        if (path.isEmpty()) return;
        const auto root = QFileInfo(path).canonicalFilePath();
        if (!isNativeGame(root)) {
            QMessageBox::warning(&window, "Not a native game folder", "Choose the folder containing ShadowOfTheTombRaider.sh and the Linux game binary, not the bin folder or a Proton installation.");
            return;
        }
        games->setCurrentItem(addGame(root));
        start->setFocus();
    });
    QObject::connect(start, &QPushButton::clicked, [&] {
        if (!games->currentItem()) return;
        const auto error = install(games->currentItem()->text(), payload(), image);
        if (!error.isEmpty()) {
            QMessageBox dialog(QMessageBox::Warning, "Installation failed", error, QMessageBox::Ok, &window);
            dialog.setTextFormat(Qt::PlainText);
            dialog.exec();
            return;
        }
        showCommand();
    });
    for (const auto& path : findGames()) addGame(path);
    const auto retained = installedRoot(image);
    if (!retained.isEmpty()) games->setCurrentItem(addGame(retained));
    else if (games->count() == 1) games->setCurrentRow(0);
    select();
    window.resize(650, 410);
    if (!retained.isEmpty() && hasCompanion(retained) && image == retained + "/bin/" + imageName) showCommand();
    else if (start->isEnabled()) start->setFocus();
    else browse->setFocus();
    window.exec();
    return 0;
}
} // namespace

int main(int argc, char** argv) {
    if (geteuid() == 0) return fail("Run the installer as your Steam user, not root.");
    const auto image = QFileInfo(qEnvironmentVariable("APPIMAGE")).canonicalFilePath();
    if (argc > 1) {
        QCoreApplication app(argc, argv);
        return headless(app.arguments(), image);
    }
    QApplication app(argc, argv);
    QApplication::setStyle("Fusion");
    return showInstaller(image);
}
