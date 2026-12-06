#include "CrashDiagnostics.h"
#include "Utils.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QXmlStreamReader>
#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

#include <windows.h>
#include <imm.h>
#include <winevt.h>

namespace CrashDiagnostics {
namespace {

struct ProcessIdentity {
    QString executable;
    DWORD pid = 0;
    quint64 created = 0;

    bool isValid() const { return !executable.isEmpty() && pid && created; }

    QString description() const
    {
        return QStringLiteral("pid=%1 created=0x%2").arg(pid).arg(created, 0, 16);
    }
};

struct CrashEvent {
    quint64 recordId = 0;
    QString time;
    QString module;
    quint64 code = 0;
    std::optional<quint64> offset;
};

quint64 creationTime(HANDLE process)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
        return 0;
    return (quint64(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

bool mayStillBeRunning(const ProcessIdentity& process)
{
    const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, process.pid);
    if (!handle)
        return GetLastError() != ERROR_INVALID_PARAMETER;
    const DWORD wait = WaitForSingleObject(handle, 0);
    const quint64 liveCreated = creationTime(handle);
    CloseHandle(handle);
    return wait != WAIT_OBJECT_0 && (!liveCreated || liveCreated == process.created);
}

quint64 readHex(QStringView text, bool* ok = nullptr)
{
    if (text.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        text = text.mid(2);
    return text.toULongLong(ok, 16);
}

QString normalizedPath(QString path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path));
}

bool saveMarker(const QString& path, const ProcessIdentity& process)
{
    QSaveFile file(path);
    const QByteArray data = QJsonDocument(QJsonObject{
        {QStringLiteral("executable"), process.executable},
        {QStringLiteral("pid"), qint64(process.pid)},
        {QStringLiteral("created"), QString::number(process.created, 16)}
    }).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

ProcessIdentity loadMarker(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 64 * 1024)
        return {};
    const auto info = QJsonDocument::fromJson(file.readAll()).object();
    const qint64 pid = info.value(QStringLiteral("pid")).toInteger();
    if (pid <= 0 || pid > MAXDWORD)
        return {};
    return {info.value(QStringLiteral("executable")).toString(), DWORD(pid),
            readHex(info.value(QStringLiteral("created")).toString())};
}

std::optional<CrashEvent> parseEvent(const QString& document, const ProcessIdentity& process)
{
    QXmlStreamReader xml(document);
    if (!xml.readNextStartElement() || xml.name() != QLatin1String("Event"))
        return std::nullopt;

    QString provider;
    QString eventId;
    CrashEvent crash;
    QHash<QString, QString> named;
    QStringList fields;
    while (xml.readNextStartElement()) {
        if (xml.name() == QLatin1String("System")) {
            while (xml.readNextStartElement()) {
                if (xml.name() == QLatin1String("EventID")) {
                    eventId = xml.readElementText();
                } else if (xml.name() == QLatin1String("EventRecordID")) {
                    crash.recordId = xml.readElementText().toULongLong();
                } else {
                    if (xml.name() == QLatin1String("Provider"))
                        provider = xml.attributes().value(QLatin1String("Name")).toString();
                    if (xml.name() == QLatin1String("TimeCreated"))
                        crash.time = xml.attributes().value(QLatin1String("SystemTime")).toString();
                    xml.skipCurrentElement();
                }
            }
        } else if (xml.name() == QLatin1String("EventData")) {
            while (xml.readNextStartElement()) {
                if (xml.name() != QLatin1String("Data")) {
                    xml.skipCurrentElement();
                    continue;
                }
                const QString name = xml.attributes().value(QLatin1String("Name")).toString();
                const QString value = xml.readElementText();
                fields.append(value);
                if (!name.isEmpty())
                    named.insert(name, value);
            }
        } else {
            xml.skipCurrentElement();
        }
    }
    if (xml.hasError() || provider != QLatin1String("Application Error") ||
        eventId != QLatin1String("1000") || !crash.recordId)
        return std::nullopt;

    // Windows 10 的旧事件没有 Name 属性，Windows 11 的具名字段不依赖顺序。
    const auto field = [&](const char* name, int index) {
        return named.isEmpty() ? fields.value(index) : named.value(QLatin1String(name));
    };
    if (readHex(field("ProcessId", 8)) != process.pid ||
        readHex(field("ProcessCreationTime", 9)) != process.created ||
        normalizedPath(field("AppPath", 10)).compare(process.executable, Qt::CaseInsensitive) != 0)
        return std::nullopt;

    bool codeOk = false;
    bool offsetOk = false;
    crash.code = readHex(field("ExceptionCode", 6), &codeOk);
    const quint64 offset = readHex(field("FaultingOffset", 7), &offsetOk);
    crash.module = QFileInfo(QDir::fromNativeSeparators(field("ModuleName", 3))).fileName();
    if (offsetOk)
        crash.offset = offset;
    if (!codeOk)
        return std::nullopt;
    return crash;
}

using EventHandle = std::unique_ptr<void, decltype(&EvtClose)>;

std::optional<CrashEvent> findEvent(const ProcessIdentity& process)
{
    // FILETIME 和 Unix 时间戳的原点差，以及 100ns 到毫秒的换算。
    constexpr quint64 epoch = 116444736000000000ULL;
    if (process.created < epoch)
        return std::nullopt;
    const auto start = QDateTime::fromMSecsSinceEpoch(qint64((process.created - epoch) / 10000), QTimeZone::UTC);
    const QString xpath = QStringLiteral(
        "*[System[Provider[@Name='Application Error'] and EventID=1000 and TimeCreated[@SystemTime >= '%1']]]")
        .arg(start.toString(Qt::ISODateWithMs));
    const EventHandle query(EvtQuery(nullptr, L"Application",
        reinterpret_cast<LPCWSTR>(xpath.utf16()), EvtQueryChannelPath | EvtQueryReverseDirection), EvtClose);
    if (!query)
        return std::nullopt;

    // 只在上次没正常退出时查询，限制启动阶段读取事件的数量和等待时间。
    QElapsedTimer budget;
    budget.start();
    for (int i = 0; i < 256 && budget.elapsed() < 400; ++i) {
        EVT_HANDLE raw = nullptr;
        DWORD count = 0;
        if (!EvtNext(query.get(), 1, &raw, 100, 0, &count))
            break;
        const EventHandle record(raw, EvtClose);
        DWORD size = 0;
        if (EvtRender(nullptr, record.get(), EvtRenderEventXml, 0, nullptr, &size, &count) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER || size > 128 * 1024)
            continue;
        std::wstring buffer(size / sizeof(wchar_t), L'\0');
        if (!EvtRender(nullptr, record.get(), EvtRenderEventXml, size, buffer.data(), &size, &count))
            continue;
        if (auto match = parseEvent(QString::fromWCharArray(buffer.c_str()), process))
            return match;
    }
    return std::nullopt;
}

QString previousRunPrefix(const ProcessIdentity& process)
{
    return QStringLiteral("run previous %1: ").arg(process.description());
}

QString previousRunMessage(const ProcessIdentity& process, const std::optional<CrashEvent>& crash)
{
    const QString key = previousRunPrefix(process);
    if (!crash)
        return key + QStringLiteral("上次退出原因未知（无匹配的 Windows 应用程序错误事件）");
    const QString offset = crash->offset ? QStringLiteral("0x%1").arg(*crash->offset, 0, 16)
                                         : QStringLiteral("未知");
    return key + QStringLiteral("上次崩溃 Windows Application/1000 record=%1 utc=%2 code=0x%3 module=%4 offset=%5")
        .arg(crash->recordId).arg(crash->time)
        .arg(crash->code, 8, 16, QLatin1Char('0'))
        .arg(crash->module, offset);
}

bool recentLogContains(const QString& path, const QString& message, bool toEndOfLine = true)
{
    QFile log(path);
    if (!log.open(QIODevice::ReadOnly) || !log.seek(std::max<qint64>(0, log.size() - 1024 * 1024)))
        return false;
    auto bytes = log.read(1024 * 1024);
    bytes.replace("\r\n", "\n");
    const QByteArray text = message.toUtf8();
    return bytes.contains(toEndOfLine ? text + '\n' : text);
}

template <typename EventLookup>
bool recoverMarker(const QString& marker, const QString& logPath, const QString& executable,
                   EventLookup lookup)
{
    const ProcessIdentity previous = loadMarker(marker);
    if (!previous.isValid() || previous.executable.compare(executable, Qt::CaseInsensitive) != 0 ||
        mayStillBeRunning(previous))
        return false;
    // 补记已经落盘但上次启动没来得及清标记时，避免再次写入同一进程的记录。
    const bool recorded = recentLogContains(logPath, previousRunPrefix(previous), false);
    return (recorded || Utils::tryLog(previousRunMessage(previous, lookup(previous)))) && QFile::remove(marker);
}

} // namespace

bool disableImeForProcess()
{
    return ImmDisableIME(DWORD(-1)) != FALSE;
}

void ResidentRun::begin(const QString& instanceKey, bool noImeRequested, bool noImeEnabled)
{
    const ProcessIdentity current{normalizedPath(QCoreApplication::applicationFilePath()),
                                  GetCurrentProcessId(), creationTime(GetCurrentProcess())};
    m_identity = current.description();
    const QString ime = noImeRequested
        ? (noImeEnabled ? QStringLiteral("disabled") : QStringLiteral("disable-failed"))
        : QStringLiteral("default");
    Utils::log(QStringLiteral("run start version=%1 %2 ime=%3").arg(QLatin1String(LTOOL_VERSION), m_identity, ime));
    if (!current.isValid())
        return;

    const QDir data(Utils::dataDir());
    if (!data.mkpath(QStringLiteral("run-state")))
        return;
    const QDir state(data.filePath(QStringLiteral("run-state")));
    // 按安装路径和账户区分标记；登录会话号变化后仍能查询上一次记录。
    const auto scope = instanceKey.section(QLatin1Char('.'), -1) + QLatin1Char('\n') + current.executable.toCaseFolded();
    const QString prefix = QString::fromLatin1(QCryptographicHash::hash(scope.toUtf8(), QCryptographicHash::Sha256).toHex());
    const QString logPath = data.filePath(QStringLiteral("log.txt"));
    const QString newMarker = state.filePath(QStringLiteral("%1-%2-%3.json").arg(prefix).arg(current.pid).arg(current.created, 0, 16));
    if (saveMarker(newMarker, current))
        m_marker = newMarker;

    for (const auto& name : state.entryList({prefix + QStringLiteral("-*.json")}, QDir::Files | QDir::NoSymLinks)) {
        const QString marker = state.filePath(name);
        if (marker != newMarker)
            recoverMarker(marker, logPath, current.executable, findEvent);
    }
}

ResidentRun::~ResidentRun()
{
    if (m_identity.isEmpty())
        return;
    const QString result = m_exitCode ? QStringLiteral(" exitCode=%1").arg(*m_exitCode)
                                     : QStringLiteral(" phase=startup");
    Utils::log(QStringLiteral("run exit %1%2").arg(m_identity, result));
    if (!m_marker.isEmpty())
        QFile::remove(m_marker);
}

int selftest()
{
    // 夹具只包含事件 1000 的字段结构，程序路径和进程创建时间均为测试值。
    const ProcessIdentity previous{QStringLiteral("C:/sample/Hotaru.exe"), 0x1234, 0x01dd001234567890};
    const QString header = QStringLiteral(R"(<Event xmlns="http://schemas.microsoft.com/win/2004/08/events/event">
      <System><Provider Name="Application Error"/><EventID>1000</EventID><EventRecordID>42</EventRecordID>
      <TimeCreated SystemTime="2026-01-02T03:04:05.1234567Z"/></System><EventData>)");
    const QString unnamed = header + QStringLiteral(R"(
      <Data>Hotaru.exe</Data><Data>1.1.2.0</Data><Data>00000000</Data>
      <Data>ntdll.dll</Data><Data>10.0.19041.5007</Data><Data>00000000</Data>
      <Data>c0000374</Data><Data>00000000000ff3c9</Data><Data>1234</Data>
      <Data>01dd001234567890</Data><Data>C:\sample\Hotaru.exe</Data></EventData></Event>)");
    const QString named = header + QStringLiteral(R"(
      <Data Name="AppPath">c:\sample\HOTARU.EXE</Data><Data Name="ProcessId">0x1234</Data>
      <Data Name="ProcessCreationTime">0x1dd001234567890</Data><Data Name="ModuleName">ntdll.dll</Data>
      <Data Name="ExceptionCode">c0000374</Data><Data Name="FaultingOffset">ff3c9</Data></EventData></Event>)");
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", label);
        failures += !ok;
    };
    const auto oldEvent = parseEvent(unnamed, previous);
    const auto newEvent = parseEvent(named, previous);
    check(oldEvent && oldEvent->recordId == 42 && oldEvent->code == 0xc0000374 &&
          oldEvent->offset == 0xff3c9 && oldEvent->module == QLatin1String("ntdll.dll") &&
          oldEvent->time == QLatin1String("2026-01-02T03:04:05.1234567Z"), "Windows 10 event");
    check(newEvent && newEvent->code == 0xc0000374, "Windows 11 event");
    auto wrong = previous;
    ++wrong.created;
    check(!parseEvent(unnamed, wrong), "reused PID");
    wrong = previous;
    ++wrong.pid;
    check(!parseEvent(unnamed, wrong), "other PID");
    wrong = previous;
    wrong.executable = QStringLiteral("C:/other/Hotaru.exe");
    check(!parseEvent(named, wrong), "other installation");
    check(previousRunMessage(previous, std::nullopt).contains(QStringLiteral("退出原因未知")),
          "unknown exit");

    // 自测的调用方已将数据根放在临时目录，使用真实日志及原子标记写入。
    const QDir data(Utils::dataDir());
    const QString marker = data.filePath(QStringLiteral("previous.json"));
    const QString log = data.filePath(QStringLiteral("log.txt"));
    const auto livePid = GetCurrentProcessId();
    const auto liveCreation = creationTime(GetCurrentProcess());
    const ProcessIdentity dead{previous.executable, livePid, liveCreation - 1};
    check(saveMarker(marker, dead) && loadMarker(marker).created == dead.created, "marker roundtrip");
    const QString message = previousRunMessage(dead, oldEvent);
    const auto matched = [&](const ProcessIdentity&) { return oldEvent; };
    const auto missing = [](const ProcessIdentity&) -> std::optional<CrashEvent> { return std::nullopt; };
    check(recoverMarker(marker, log, dead.executable, matched) && recentLogContains(log, message),
          "crash report persisted");
    check(saveMarker(marker, dead) && recoverMarker(marker, log, dead.executable, missing),
          "report retry removes marker even if the event has been cleared");
    QFile text(log);
    check(text.open(QIODevice::ReadOnly) &&
          text.readAll().count(message.toUtf8()) == 1, "report retry deduplicated");
    text.close();

    const ProcessIdentity unknown{previous.executable, livePid, liveCreation - 2};
    check(saveMarker(marker, unknown) && recoverMarker(marker, log, unknown.executable, missing) &&
          recentLogContains(log, previousRunMessage(unknown, std::nullopt)), "unknown exit persisted");
    check(mayStillBeRunning({previous.executable, livePid, liveCreation}), "live process kept");
    check(!mayStillBeRunning({previous.executable, livePid, liveCreation - 1}), "live reused PID ignored");
    const auto runningMarkers = [&] {
        return QDir(data.filePath(QStringLiteral("run-state"))).entryList({QStringLiteral("*.json")}, QDir::Files);
    };
    {
        ResidentRun run;
        run.begin(QStringLiteral("Hotaru.test.account"), false, false);
        check(runningMarkers().size() == 1, "resident marker created");
        run.setExitCode(0);
    }
    check(runningMarkers().isEmpty() && recentLogContains(log, QStringLiteral(" exitCode=0")), "normal exit recorded");
    return failures ? 1 : 0;
}

} // namespace CrashDiagnostics
