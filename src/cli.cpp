#include "cli.h"

#include "fileops.h"
#include "foldermodel.h"
#include "thumbnails.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QSaveFile>
#include <QStandardPaths>
#include <cstdio>

namespace {

void print(FILE *stream, const QString &text) {
    fprintf(stream, "%s\n", qPrintable(text));
}

void print(const QJsonObject &object) {
    fprintf(stdout, "%s", QJsonDocument(object).toJson().constData());
    fputc('\n', stdout);
}

int fail(const QString &message) {
    print(stderr, message);
    return 1;
}

QString toIso(const QDateTime &when) {
    return when.isValid() ? when.toString(Qt::ISODateWithMs) : QString();
}

QJsonObject entryJson(const FolderModel::Entry &entry) {
    QJsonObject object;
    object["name"] = entry.name;
    object["path"] = entry.path;
    object["isDir"] = entry.isDir;
    object["size"] = qint64(entry.size);
    object["modified"] = toIso(entry.modified);
    object["kind"] = entry.kind;
    object["mime"] = entry.mime;
    object["extension"] = entry.extension;
    object["icon"] = entry.icon;
    object["itemCount"] = entry.itemCount;
    object["depth"] = entry.depth;
    QJsonArray details;
    for (const auto &detail : entry.details)
        details << QJsonValue::fromVariant(detail);
    object["details"] = details;
    QJsonArray peek;
    for (const auto &picture : entry.peek)
        peek << picture;
    object["peek"] = peek;
    return object;
}

struct Command {
    QCommandLineParser parser;
    Command(const QString &name, const QString &description) {
        parser.setApplicationDescription(description);
        parser.addHelpOption();
        parser.addPositionalArgument(name, description, name);
    }
    void json() { parser.addOption({"json", "Print the result as JSON"}); }
    QString argument(int index) const { return parser.positionalArguments().value(index); }
    QStringList targets() const { return parser.positionalArguments().mid(1); }
};

int listCmd(const QStringList &arguments) {
    Command command("list", "List a folder's contents as JSON.");
    command.json();
    command.parser.addOption({"hidden", "Include hidden files."});
    command.parser.addOption({"sort", "Sort mode: name, kind, newest, oldest, size.", "mode", "name"});
    command.parser.process(arguments);
    const QString path = command.argument(1);
    if (path.isEmpty())
        return fail("Name a folder.");
    QString sort = command.parser.value("sort");
    if (sort == "newest")
        sort = "modified";
    QString error;
    const auto entries = FolderModel::list(path, command.parser.isSet("hidden"),
                                           sort, &error);
    if (!error.isEmpty())
        return fail(path + ": " + error);
    const bool json = command.parser.isSet("json");
    QJsonArray list;
    for (const auto &entry : entries)
        list << entryJson(entry);
    if (json)
        print({{"folder", QFileInfo(path).absoluteFilePath()}, {"entries", list}});
    else
        for (const auto &entry : entries)
            print(stdout, QString("%1  %2  %3")
                              .arg(entry.isDir ? "d" : "-")
                              .arg(entry.size, 10)
                              .arg(entry.name));
    return 0;
}

int infoCmd(const QStringList &arguments) {
    Command command("info", "Report a file or folder's details as JSON.");
    command.json();
    command.parser.process(arguments);
    const QString path = command.argument(1);
    if (path.isEmpty())
        return fail("Name a file or folder.");
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink())
        return fail(path + ": no such file or folder.");
    QMimeDatabase mimes;
    const auto entry = FolderModel::entryFor(info, mimes);
    const bool json = command.parser.isSet("json");
    if (json)
        print(entryJson(entry));
    else
        print(stdout, QString("%1  %2  %3  %4")
                      .arg(entry.isDir ? "dir" : entry.kind)
                      .arg(entry.size)
                      .arg(toIso(entry.modified))
                      .arg(entry.path));
    return 0;
}

int thumbnailCmd(const QStringList &arguments) {
    Command command("thumbnail", "Report a file's cached thumbnail as JSON.");
    command.json();
    command.parser.addOption({"size", "Thumbnail size: 128, 256, 512, 1024.", "pixels", "128"});
    command.parser.process(arguments);
    const QString path = command.argument(1);
    if (path.isEmpty())
        return fail("Name a file.");
    const QFileInfo info(path);
    if (!info.isFile())
        return fail(path + ": not a readable file.");
    Thumbnails thumbnails;
    QImage image;
    const auto probe = thumbnails.loadCached(path, command.parser.value("size").toInt(), &image);
    const bool json = command.parser.isSet("json");
    QJsonObject result;
    result["path"] = path;
    result["size"] = command.parser.value("size").toInt();
    result["cached"] = probe == Thumbnails::CacheLookup::Hit;
    result["modified"] = toIso(info.lastModified());
    result["dimensions"] = image.isNull() ? QJsonValue() : QString("%1x%2").arg(image.width()).arg(image.height());
    if (json)
        print(result);
    else
        print(stdout, probe == Thumbnails::CacheLookup::Hit
                          ? QString("thumbnail: %1 (%2x%3)").arg(path).arg(image.width()).arg(image.height())
                          : QString("no thumbnail: %1").arg(path));
    return 0;
}

int trashCmd(const QStringList &arguments) {
    Command command("trash", "Move files to the trash.");
    command.json();
    command.parser.process(arguments);
    const QStringList paths = command.targets();
    if (paths.isEmpty())
        return fail("Name files or folders to trash.");
    int errors = 0;
    for (const QString &path : paths) {
        QString error;
        if (FileOps::trashOne(path, &error).isEmpty() && !error.isEmpty()) {
            print(stderr, path + ": " + error);
            ++errors;
        }
    }
    return errors ? 1 : 0;
}

int restoreCmd(const QStringList &arguments) {
    Command command("restore", "Restore trashed files to where they came from.");
    command.json();
    command.parser.process(arguments);
    const QStringList paths = command.targets();
    if (paths.isEmpty())
        return fail("Name trashed files or folders to restore.");
    FileOps::Job job;
    int errors = 0;
    for (const QString &path : paths) {
        QString error;
        if (FileOps::restoreOne(path, &error, &job).isEmpty() && !error.isEmpty()) {
            print(stderr, path + ": " + error);
            ++errors;
        }
    }
    return errors ? 1 : 0;
}

QString bundledSkill() {
    QFile file(":/skill.md");
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromUtf8(file.readAll());
}

int skillCmd(const QStringList &arguments) {
    Command command("skill", "Print the agent skill, or install it with: folio skill install.");
    command.parser.addPositionalArgument("install", "Copy to ~/.agents/skills/folio and link into ~/.claude/skills",
                                         "[install]");
    command.parser.process(arguments);
    const QString text = bundledSkill();
    if (text.isEmpty())
        return fail("No skill bundled.");
    if (command.argument(1).isEmpty()) {
        fputs(text.toUtf8().constData(), stdout);
        return 0;
    }
    if (command.argument(1) != "install")
        return fail("Use folio skill to print the skill, or folio skill install.");
    const QDir home = QDir::home();
    const QString directory = home.filePath(".agents/skills/folio");
    QSaveFile file(directory + "/SKILL.md");
    if (!QDir().mkpath(directory) || !file.open(QIODevice::WriteOnly) ||
        file.write(text.toUtf8()) < 0 || !file.commit())
        return fail("Could not write " + file.fileName());
    print(stdout, "Installed " + file.fileName());
    if (!home.exists(".claude"))
        return 0;
    const QString link = home.filePath(".claude/skills/folio");
    const QFileInfo existing(link);
    if (existing.isSymLink())
        QFile::remove(link);
    else if (existing.exists())
        return fail(link + " exists and is not a link; leaving it alone.");
    if (!home.mkpath(".claude/skills") || !QFile::link("../../.agents/skills/folio", link))
        return fail("Could not link " + link);
    print(stdout, "Linked " + link);
    return 0;
}

int helpCmd(const QStringList & /*arguments*/) {
    print(stdout, "Usage: folio <command> [options]\n\n" + cliSummary());
    return 0;
}

} // namespace

QString cliSummary() {
    return "Commands that need no display (folio help <command> for options):\n"
           "  list <folder>       List a folder's contents\n"
           "  info <path>         Report a file or folder's details\n"
           "  thumbnail <file>    Report a file's cached thumbnail\n"
           "  trash <path>…       Move files to the trash\n"
           "  restore <path>…     Restore trashed files\n"
           "  skill [install]     Print the skill for coding agents, or install it";
}

bool isCliCommand(const QString &word) {
    return QStringList{"list", "info", "thumbnail", "trash", "restore", "skill", "help"}.contains(word);
}

int runCli(const QStringList &arguments) {
    const QString command = arguments.value(1);
    if (command == "list")
        return listCmd(arguments);
    if (command == "info")
        return infoCmd(arguments);
    if (command == "thumbnail")
        return thumbnailCmd(arguments);
    if (command == "trash")
        return trashCmd(arguments);
    if (command == "restore")
        return restoreCmd(arguments);
    if (command == "skill")
        return skillCmd(arguments);
    return helpCmd(arguments);
}
