#include "FileIndexer.h"
#include "FileFilters.h"
#include "WebShortcuts.h"
#include "platform/Paths.h"
#include "UsnIndex.h"
#include "Utils.h"

#include <QtConcurrent/QtConcurrentRun>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QSaveFile>
#include <QSettings>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>
#include <winioctl.h>

namespace {

constexpr int kFileMatchLevels = 6;
constexpr int kFileKindLevels = 3;
constexpr int kFileBucketCount = kFileMatchLevels * kFileKindLevels;

struct QueryToken {
    QString value;
    qsizetype begin;
    qsizetype end;
    bool quoted;
};

QVector<QueryToken> queryTokens(const QString& input)
{
    QVector<QueryToken> tokens;
    QString value;
    bool inQuote = false;
    bool quoted = false;
    qsizetype begin = 0;
    for (qsizetype i = 0; i <= input.size(); ++i) {
        if (i == input.size() || (!inQuote && input[i].isSpace())) {
            if (i > begin)
                tokens.append({value, begin, i, quoted});
            value.clear();
            quoted = false;
            begin = i + 1;
        } else if (input[i] == QLatin1Char('"')) {
            inQuote = !inQuote;
            quoted = true;
        } else {
            value += input[i];
        }
    }
    return tokens;
}

QStringList extensionsOf(QString value, QChar separator)
{
    auto parts = value.toCaseFolded().split(separator);
    for (auto& part : parts)
        if (part.startsWith('.'))
            part.remove(0, 1);
    return parts.contains(QString()) ? QStringList{} : parts;
}

bool knownExtension(const QString& ext)
{
    for (const auto& option : FileFilters::options())
        if (option.extensions.contains(ext))
            return true;
    static const QStringList common = {"pdf", "txt", "md", "doc", "docx", "xls", "xlsx", "ppt", "pptx",
        "csv", "rtf", "odt", "ods", "odp", "json", "xml", "html", "log", "lnk", "iso"};
    return common.contains(ext);
}

bool hasExtension(QStringView name, const QString& extension)
{
    const qsizetype dot = name.size() - extension.size() - 1;
    return dot > 0 && name[dot] == QLatin1Char('.') && name.sliced(dot + 1) == extension;
}

struct FileQuery {
    QStringList words;
    QStringList paths;
    QStringList extensions;
    QVector<const FileFilters::Option*> types;
    QString exact;
    QString literalName;
    QByteArray probe;
    bool probePath = false;
    bool valid = true;

    explicit FileQuery(const QString& input, const QString& defaultType, bool interpretFilters)
    {
        const auto expression = interpretFilters ? FileIndexer::typeExpression(input)
                                                  : FileIndexer::TypeExpression{input, {}};
        for (const auto& id : expression.types)
            types << FileFilters::find(id);
        if (types.isEmpty())
            if (const auto* option = FileFilters::find(defaultType))
                types << option;
        auto tokens = queryTokens(expression.remainder);
        if (interpretFilters && !WebShortcuts::looksLikeUrl(input)
            && !tokens.isEmpty() && !tokens.last().quoted && tokens.last().value.contains('|')) {
            const auto suffixes = extensionsOf(tokens.last().value, '|');
            if (suffixes.size() > 1 && std::all_of(suffixes.cbegin(), suffixes.cend(), knownExtension)) {
                extensions << suffixes;
                tokens.removeLast();
            }
        }
        for (const auto& token : tokens)
            add(token.value, interpretFilters);
        valid &= !words.isEmpty() || !paths.isEmpty() || !extensions.isEmpty() || !exact.isEmpty() || !types.isEmpty();
        literalName = words.join(' ');
        QString candidate = exact;
        for (const auto& word : words)
            if (word.size() > candidate.size())
                candidate = word;
        if (candidate.isEmpty() && !paths.isEmpty()) {
            candidate = paths.first();
            probePath = true;
        }
        if (candidate.isEmpty() && extensions.size() == 1)
            candidate = '.' + extensions.first();
        probe = candidate.toUtf8();
    }

    void add(const QString& token, bool interpretFilters)
    {
        if (token.isEmpty())
            return;
        QString term = token.toCaseFolded();
        if (interpretFilters && term.startsWith("ext:")) {
            const auto suffixes = extensionsOf(term.mid(4), ';');
            valid &= !suffixes.isEmpty();
            extensions << suffixes;
        } else if (term.startsWith("name:")) {
            term.remove(0, 5);
            valid &= !term.isEmpty() && (exact.isEmpty() || exact == term);
            exact = term;
        } else if (term.startsWith("path:") || term.contains('/') || term.contains('\\')
                   || (term.size() == 2 && term[0].isLetter() && term[1] == ':')) {
            if (term.startsWith("path:"))
                term.remove(0, 5);
            valid &= !term.isEmpty();
            paths << QDir::fromNativeSeparators(term);
        } else {
            words << term;
        }
    }
};

bool startsWord(QStringView stem, QStringView query)
{
    for (qsizetype i = 1; i < stem.size(); ++i) {
        const QChar previous = stem[i - 1];
        if ((previous.isSpace() || previous == '-' || previous == '_' || previous == '.')
            && stem.sliced(i).startsWith(query))
            return true;
    }
    return false;
}

int fileBucket(const QString& name, const QString& path, const FileQuery& query, bool isDir)
{
    const QString folded = name.toCaseFolded();
    if (!query.exact.isEmpty() && folded != query.exact)
        return -1;
    for (const auto& word : query.words)
        if (!folded.contains(word))
            return -1;
    if (!query.paths.isEmpty()) {
        const auto foldedPath = path.toCaseFolded();
        for (const auto& part : query.paths)
            if (!foldedPath.contains(part))
                return -1;
    }

    const qsizetype dot = folded.lastIndexOf('.');
    const auto stem = QStringView(folded).first(dot > 0 && !isDir ? dot : folded.size());
    const auto suffix = QStringView(folded).sliced(dot + 1);
    if (!query.extensions.isEmpty() && (dot <= 0 || isDir
        || std::none_of(query.extensions.cbegin(), query.extensions.cend(),
            [&](const QString& ext) { return hasExtension(folded, ext); })))
        return -1;
    for (const auto* type : query.types) {
        if (type->id == QLatin1String("all"))
            continue;
        if (type->id == QLatin1String("dir") ? !isDir : isDir)
            return -1;
        if (!type->extensions.isEmpty() &&
            std::none_of(type->extensions.cbegin(), type->extensions.cend(),
                [&](const QString& extension) { return hasExtension(folded, extension); }))
            return -1;
    }

    int level = 0;
    if (query.exact.isEmpty() && !query.words.isEmpty() && folded != query.literalName) {
        level = 1;
        if (stem != query.literalName) {
            for (const auto& word : query.words) {
                const int score = folded.startsWith(word) ? 2 : startsWord(stem, word) ? 3
                    : stem.contains(word) ? 4 : 5;
                level = qMax(level, score);
            }
        }
    }
    const bool executable = dot > 0 && (suffix == u"exe" || suffix == u"lnk" || suffix == u"cmd" || suffix == u"bat");
    const int kind = isDir ? 2 : executable ? 0 : 1;
    return level * kFileKindLevels + kind;
}

// 快索引 + 深索引共用的跳过名单（目录名，忽略大小写）
const QStringList& skipDirNames()
{
    static const QStringList names = {
        "AppData", "Application Data", "$Recycle.Bin", "System Volume Information",
        ".git", ".svn", ".vs", ".idea", "node_modules", "__pycache__",
        ".venv", "venv", "site-packages", ".cargo", ".rustup", ".gradle", ".m2",
        "WinSxS", "WindowsApps", "Installer", "servicing", "WinRE", "Panther",
        "target", "CMakeFiles",
    };
    return names;
}

QSet<QString> exclusionNames(const QSettings& config)
{
    QSet<QString> names;
    for (const auto& name : skipDirNames())
        names.insert(name.toCaseFolded());
    for (const auto& name : config.value("index/exclusions").toStringList())
        names.insert(name.trimmed().toCaseFolded());
    return names;
}

QString rootPrefix(const QString& root)
{
    return root.endsWith('/') ? root : root + '/';
}

QString nativeSearchPath(const QString& path)
{
    const QString native = QDir::toNativeSeparators(path);
    if (native.startsWith(QStringLiteral("\\\\")))
        return QStringLiteral("\\\\?\\UNC\\") + native.mid(2);
    return QStringLiteral("\\\\?\\") + native;
}

constexpr int kQuickLimit = 200000;
constexpr int kDirectoryDepth = 32;
constexpr DWORD kExcludedAttributes = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT;

struct Coverage {
    int unreadable = 0;
    bool limit = false;
    bool depthLimited = false;
};

template <class Add>
bool walkTree(const QString& dir, int depth, const QSet<QString>& exclusions, Coverage& coverage, const Add& add)
{
    if (depth < 0 || coverage.limit)
        return true;
    const auto pattern = nativeSearchPath(rootPrefix(dir) + '*');
    WIN32_FIND_DATAW item{};
    const HANDLE found = FindFirstFileExW(reinterpret_cast<LPCWSTR>(pattern.utf16()), FindExInfoBasic,
                                          &item, FindExSearchNameMatch, nullptr, 0);
    if (found == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND)
            return true;
        ++coverage.unreadable;
        return false;
    }
    do {
        const QString name = QString::fromWCharArray(item.cFileName);
        if (name == "." || name == ".." || (item.dwFileAttributes & kExcludedAttributes)
            || name.startsWith('$') || exclusions.contains(name.toCaseFolded()))
            continue;
        const bool isDir = (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const auto path = rootPrefix(dir) + name;
        if (!add(name, path, isDir)) {
            coverage.limit = true;
            break;
        }
        if (isDir && depth == 0)
            coverage.depthLimited = true;
        if (isDir)
            walkTree(path, depth - 1, exclusions, coverage, add);
    } while (!coverage.limit && FindNextFileW(found, &item));
    if (!coverage.limit && GetLastError() != ERROR_NO_MORE_FILES)
        ++coverage.unreadable;
    FindClose(found);
    return true;
}

DWORD attributesOf(const QString& path)
{
    const auto native = nativeSearchPath(path);
    return GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
}

// 所有固定磁盘根（不含光驱/网络盘）
QStringList fixedDriveRoots()
{
    QStringList roots;
    for (const QStorageInfo& si : QStorageInfo::mountedVolumes()) {
        if (!si.isReady() || si.device().isEmpty())
            continue;
        const QString root = si.rootPath();
        if (root.size() < 2 || root[1] != ':')
            continue;
        const UINT type = GetDriveTypeW((LPCWSTR)QDir::toNativeSeparators(root).utf16());
        if (type == DRIVE_FIXED)
            roots.append(root);
    }
    return roots;
}

QString volumeIdentity(const QString& root)
{
    const QString nativeRoot = QDir::toNativeSeparators(rootPrefix(root));
    WCHAR name[64]{};
    if (!GetVolumeNameForVolumeMountPointW(reinterpret_cast<LPCWSTR>(nativeRoot.utf16()), name, DWORD(std::size(name))))
        return {};
    return QString::fromWCharArray(name).toCaseFolded();
}

constexpr quint64 kRecordNumberMask = 0x0000FFFFFFFFFFFFull;
constexpr qsizetype kDeltaLimit = 30000;

// 映射视图里的一条打包条目（21 字节，与 deepindex.dat 的存储布局一致）
#pragma pack(push, 1)
struct PackedDeepEntry {
    quint32 offset;
    quint32 len;
    quint32 nameStart;
    quint8 isDir;
    quint64 frn;
};
#pragma pack(pop)

constexpr int kPackedEntrySize = 21;
static_assert(sizeof(PackedDeepEntry) == kPackedEntrySize);

// ---------- 实时监听（快索引） ----------

constexpr DWORD kQuickWatchBuffer = 64 * 1024;

struct WatchRoot {
    FileIndexer::QuickRoot scope;
    HANDLE dir = INVALID_HANDLE_VALUE;
    HANDLE event = nullptr;
    OVERLAPPED ov {};
    QByteArray buffer = QByteArray(kQuickWatchBuffer, '\0');

    ~WatchRoot()
    {
        disconnect();
        if (event)
            CloseHandle(event);
    }

    void disconnect()
    {
        if (dir == INVALID_HANDLE_VALUE)
            return;
        CancelIoEx(dir, &ov);
        DWORD bytes = 0;
        GetOverlappedResult(dir, &ov, &bytes, TRUE);
        CloseHandle(dir);
        dir = INVALID_HANDLE_VALUE;
    }

    bool arm()
    {
        ResetEvent(event);
        ov = {};
        ov.hEvent = event;
        return ReadDirectoryChangesW(dir, buffer.data(), DWORD(buffer.size()), TRUE,
                                     FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
                                     nullptr, &ov, nullptr) != 0;
    }

    bool open()
    {
        const QString native = nativeSearchPath(scope.dir);
        dir = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_LIST_DIRECTORY,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (dir == INVALID_HANDLE_VALUE)
            return false;
        if (arm())
            return true;
        disconnect();
        return false;
    }
};

struct WatchCtx {
    HANDLE stopEvent = nullptr;
    QVector<FileIndexer::QuickRoot> scanRoots;
    QSet<QString> exclusions;
    std::vector<std::unique_ptr<WatchRoot>> roots;
    std::thread thread;

    ~WatchCtx()
    {
        roots.clear();
        if (stopEvent)
            CloseHandle(stopEvent);
    }
};

bool pathIndexable(const QString& path, const QSet<QString>& exclusions)
{
    const auto parts = path.split('/', Qt::SkipEmptyParts);
    return std::none_of(parts.cbegin(), parts.cend(), [&](const QString& part) {
        return exclusions.contains(part.toCaseFolded()) || part.startsWith('$');
    });
}

} // namespace

FileIndexer& FileIndexer::instance()
{
    static FileIndexer inst;
    return inst;
}

FileIndexer::~FileIndexer()
{
    stopWatchers();
    unmapSnapshot();
}

int FileIndexer::count() const
{
    QReadLocker lock(&m_lock);
    return m_entries.size();
}

int FileIndexer::deepCount() const
{
    QReadLocker lock(&m_lock);
    int n = 0;
    for (const auto& volume : m_base) {
        n += int(volume.count);
        if (auto delta = m_vols.constFind(volume.key()); delta != m_vols.cend())
            n += delta->added.size() - delta->removed.size();
    }
    return qMax(0, n);
}

QVector<FileIndexer::QuickRoot> FileIndexer::quickRoots()
{
    QVector<QuickRoot> roots;
    const auto add = [&roots](const QString& dir, int depth) {
        if (!dir.isEmpty())
            roots.append({dir, depth});
    };
    add(Platform::knownDir(Platform::KnownDir::UserDesktop), 4);
    add(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation), 3);
    add(QStandardPaths::writableLocation(QStandardPaths::DownloadLocation), 3);
    add(QStandardPaths::writableLocation(QStandardPaths::PicturesLocation), 2);
    add(QStandardPaths::writableLocation(QStandardPaths::MusicLocation), 2);
    add(QStandardPaths::writableLocation(QStandardPaths::MoviesLocation), 2);
    add(QStandardPaths::writableLocation(QStandardPaths::HomeLocation), 1);
    const QSettings config(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    const auto additional = config.value("index/roots").toStringList();
    for (const QString& raw : additional) {
        const QString root = QDir::cleanPath(QDir::fromNativeSeparators(raw.trimmed()));
        if (!QDir::isAbsolutePath(root) || root.startsWith(':'))
            continue;
        const auto key = root.toCaseFolded();
        const auto found = std::find_if(roots.begin(), roots.end(), [&](const QuickRoot& entry) {
            return entry.dir.toCaseFolded() == key;
        });
        if (found == roots.end())
            roots.prepend({root, kDirectoryDepth, true});
        else
            *found = {root, kDirectoryDepth, true};
    }
    return roots;
}

bool FileIndexer::restoreCachedSnapshot()
{
    QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    QWriteLocker lock(&m_lock);
    if (m_running.loadRelaxed())
        return false;
    m_deepEnabled = cfg.value("index/deep", true).toBool();
    if (!m_deepEnabled)
        return false;
    if (!m_mapView && !mapSnapshot(Utils::dataDir() + "/deepindex.dat"))
        return false;
    verifyCachedVolumes();
    return true;
}

QString FileIndexer::indexStatus(bool includeVolumes) const
{
    QReadLocker lock(&m_lock);
    const bool updating = m_running.loadRelaxed() != 0;
    if (updating && !includeVolumes)
        return QStringLiteral("正在更新文件索引");
    QStringList lines;
    if (updating)
        lines << QStringLiteral("正在更新文件索引");
    if (!m_deepEnabled)
        lines << QStringLiteral("深索引已关闭，使用快索引");
    else if (!m_indexError.isEmpty())
        lines << (m_mapView ? QStringLiteral("保留上次快照") : QStringLiteral("仅快索引可用"))
                 + QStringLiteral(" · ") + m_indexError;
    else if (!m_liveError.isEmpty() || m_snapshotNeedsRewrite)
        lines << QStringLiteral("部分卷索引待更新");
    else if (m_mapView)
        lines << QStringLiteral("文件索引已就绪");
    else
        lines << QStringLiteral("深索引未就绪");
    if (!m_liveError.isEmpty())
        lines << m_liveError;
    if (includeVolumes && m_mapView) {
        if (m_lastPublished.isValid())
            lines << QStringLiteral("最近成功更新 %1").arg(m_lastPublished.toString("yyyy-MM-dd HH:mm:ss"));
        for (const auto& volume : m_base) {
            const auto delta = m_vols.constFind(volume.key());
            const auto updated = delta != m_vols.cend() && delta->updated.isValid() ? delta->updated : volume.updated;
            const auto method = volume.method.isEmpty() ? QStringLiteral("快照来源待确认") : volume.method;
            const auto entries = delta == m_vols.cend() ? int(volume.count)
                : qMax(0, int(volume.count) + int(delta->added.size()) - int(delta->removed.size()));
            auto line = QStringLiteral("%1  %2  %3 条").arg(volume.root, method).arg(entries);
            if (updated.isValid())
                line += QStringLiteral(" · %1").arg(updated.toString("yyyy-MM-dd HH:mm:ss"));
            lines << line;
        }
    }
    if (includeVolumes)
        lines += m_directoryStatus;
    return lines.join('\n');
}

bool FileIndexer::clearCache(QString* error)
{
    QWriteLocker lock(&m_lock);
    if (m_running.loadRelaxed()) {
        *error = QStringLiteral("索引正在更新，请在更新结束后重试。");
        return false;
    }
    const QString path = Utils::dataDir() + "/deepindex.dat";
    unmapSnapshot();
    QFile snapshot(path);
    if (snapshot.exists() && !snapshot.remove()) {
        if (mapSnapshot(path))
            verifyCachedVolumes();
        *error = QStringLiteral("无法清除快照：%1").arg(snapshot.errorString());
        return false;
    }
    resetDelta();
    m_lastPublished = {};
    m_snapshotNeedsRewrite = false;
    m_indexError.clear();
    m_liveError.clear();
    QFile oldState(Utils::dataDir() + "/usnstate.dat");
    if (oldState.exists() && !oldState.remove()) {
        *error = QStringLiteral("无法清除旧游标：%1").arg(oldState.errorString());
        return false;
    }
    return true;
}

void FileIndexer::reindexAsync(bool forceDeep)
{
    refreshAsync(forceDeep, false);
}

void FileIndexer::refreshAsync(bool forceDeep, bool liveOnly)
{
    if (!m_running.testAndSetRelaxed(0, 1)) {
        m_pendingForce |= forceDeep;
        return;
    }
    if (!liveOnly && m_refreshTimer)
        m_refreshTimer->stop();
    if (m_liveTimer)
        m_liveTimer->stop();
    if (!liveOnly)
        emit indexingStarted();

    auto future = QtConcurrent::run([this, forceDeep, liveOnly]() -> SyncResult {
        QElapsedTimer timer;
        timer.start();
        const QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
        const bool enabled = cfg.value("index/deep", true).toBool();
        const auto exclusions = exclusionNames(cfg);
        if (!liveOnly) {
            {
                QWriteLocker lock(&m_lock);
                m_deepEnabled = enabled;
                if (enabled && !m_mapView) {
                    if (mapSnapshot(Utils::dataDir() + "/deepindex.dat"))
                        verifyCachedVolumes();
                } else if (!enabled) {
                    unmapSnapshot();
                    resetDelta();
                    m_lastPublished = {};
                    m_snapshotNeedsRewrite = false;
                    m_indexError.clear();
                    m_liveError.clear();
                }
            }
            startWatchers(quickRoots(), exclusions);
        }
        if (!enabled)
            return {};

        const int limit = qBound(100000, cfg.value("index/maxEntries", 5000000).toInt(), 20000000);
        const int hours = qBound(0, cfg.value("index/refreshHours", 6).toInt(), 168);
        const auto result = syncVolumes(forceDeep, liveOnly, limit, exclusions, hours);
        if (!liveOnly)
            Utils::log(QStringLiteral("文件索引刷新耗时 %1 ms · 快索引 %2 · 深索引 %3")
                           .arg(timer.elapsed()).arg(count()).arg(deepCount()));
        return result;
    });

    auto* watcher = new QFutureWatcher<SyncResult>(this);
    connect(watcher, &QFutureWatcher<SyncResult>::finished, this, [this, watcher, liveOnly] {
        const auto result = watcher->result();
        watcher->deleteLater();
        const QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
        const int hours = qBound(0, cfg.value("index/refreshHours", 6).toInt(), 168);
        if (!liveOnly && hours > 0) {
            if (!m_refreshTimer) {
                m_refreshTimer = new QTimer(this);
                m_refreshTimer->setSingleShot(true);
                connect(m_refreshTimer, &QTimer::timeout, this, [this] { reindexAsync(); });
            }
            m_refreshTimer->start(hours * 3600 * 1000);
        }
        if ((hours > 0 && result.live) || result.more) {
            if (!m_liveTimer) {
                m_liveTimer = new QTimer(this);
                m_liveTimer->setSingleShot(true);
                connect(m_liveTimer, &QTimer::timeout, this, [this] { refreshAsync(false, true); });
            }
            m_liveTimer->start(2000);
        }
        m_running.storeRelaxed(0);
        if (!liveOnly || result.changed)
            emit indexingFinished(count() + deepCount());
        if (std::exchange(m_pendingForce, false))
            reindexAsync(true);
        else if (m_refreshTimer && hours && !m_refreshTimer->isActive())
            reindexAsync();
    });
    watcher->setFuture(future);
}

// ---------- 深索引：映射快照 ----------

void FileIndexer::unmapSnapshot()
{
    if (m_mapView)
        UnmapViewOfFile(m_mapView);
    if (m_mapObj)
        CloseHandle(m_mapObj);
    if (m_mapFile && m_mapFile != INVALID_HANDLE_VALUE)
        CloseHandle((HANDLE)m_mapFile);
    m_mapView = nullptr;
    m_mapObj = nullptr;
    m_mapFile = nullptr;
    m_base.clear();
}

bool FileIndexer::mapSnapshot(const QString& path)
{
    HANDLE file = CreateFileW((LPCWSTR)QDir::toNativeSeparators(path).utf16(),
                              GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart < 9) {
        CloseHandle(file);
        return false;
    }
    HANDLE mapObj = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapObj) {
        CloseHandle(file);
        return false;
    }
    void* view = MapViewOfFile(mapObj, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(mapObj);
        CloseHandle(file);
        return false;
    }

    // 解析卷头（只读头信息，数据本体留在映射视图里）
    const char* p = (const char*)view;
    const char* end = (const char*)view + sz.QuadPart;
    auto readU32 = [&](quint32* out) {
        if (end - p < 4) return false;
        memcpy(out, p, 4); p += 4; return true;
    };
    auto readU64 = [&](quint64* out) {
        if (end - p < 8) return false;
        memcpy(out, p, 8); p += 8; return true;
    };

    const auto readText = [&](QString* result) {
        quint32 length = 0;
        if (!readU32(&length) || length > 16 * 1024 || length > end - p)
            return false;
        *result = QString::fromUtf8(p, length);
        p += length;
        return true;
    };
    QVector<MappedVol> base;
    quint32 volCount = 0;
    const bool withIdentity = memcmp(p, "LTDI3", 5) == 0;
    bool ok = withIdentity || memcmp(p, "LTDI2", 5) == 0;
    if (ok) {
        p += 5;
        ok = readU32(&volCount) && volCount <= 64;
    }
    if (ok) {
        for (quint32 vi = 0; vi < volCount && ok; ++vi) {
            MappedVol v;
            if (!readText(&v.root) || v.root.isEmpty()) { ok = false; break; }
            if (withIdentity) {
                quint64 updated = 0;
                if (!readText(&v.identity) || !readText(&v.method) || !readU64(&updated)) {
                    ok = false;
                    break;
                }
                v.updated = QDateTime::fromMSecsSinceEpoch(qint64(updated));
            }
            if (!readU64(&v.journalId) || !readU64(&v.nextUsn)) { ok = false; break; }
            quint32 count = 0, arenaLen = 0;
            if (!readU32(&count) || !readU32(&arenaLen) || count > 20000000u) { ok = false; break; }
            const qint64 need = qint64(count) * kPackedEntrySize + arenaLen;
            if (need > end - p) { ok = false; break; }
            v.entryOff = quint64(p - (const char*)view);
            v.arenaOff = v.entryOff + quint64(count) * kPackedEntrySize;
            v.count = count;
            v.arenaLen = arenaLen;
            p += need;
            base.append(v);
        }
    }
    if (!ok || p != end) {
        UnmapViewOfFile(view);
        CloseHandle(mapObj);
        CloseHandle(file);
        return false;
    }

    m_mapFile = file;
    m_mapObj = mapObj;
    m_mapView = view;
    m_base = base;
    m_lastPublished = QFileInfo(path).lastModified();
    return true;
}

void FileIndexer::verifyCachedVolumes()
{
    const auto removed = std::remove_if(m_base.begin(), m_base.end(), [&](const MappedVol& volume) {
        if (volume.identity.isEmpty() || volume.identity == volumeIdentity(volume.root))
            return false;
        m_vols.remove(volume.key());
        return true;
    });
    m_snapshotNeedsRewrite |= removed != m_base.end();
    m_base.erase(removed, m_base.end());
}

// ---------- 深索引：全量重建 ----------

void FileIndexer::resetDelta()
{
    m_vols.clear();
}

void FileIndexer::recordError(const QString& error)
{
    QWriteLocker lock(&m_lock);
    m_indexError = error;
    Utils::log(QStringLiteral("文件索引刷新失败 · %1").arg(error));
}

bool FileIndexer::publishSnapshot(QSaveFile& file, const QString& path, const QSet<QString>& retained)
{
    QWriteLocker lock(&m_lock);
    const bool hadSnapshot = m_mapView != nullptr;
    const auto lastPublished = m_lastPublished;
    unmapSnapshot();
    if (!file.commit()) {
        if (hadSnapshot && mapSnapshot(path)) {
            m_lastPublished = lastPublished;
            if (m_snapshotNeedsRewrite)
                verifyCachedVolumes();
        } else {
            resetDelta();
        }
        m_indexError = QStringLiteral("快照替换失败：%1").arg(file.errorString());
    } else {
        m_lastPublished = {};
        if (mapSnapshot(path)) {
            for (auto it = m_vols.begin(); it != m_vols.end(); ) {
                if (retained.contains(it.key()))
                    ++it;
                else
                    it = m_vols.erase(it);
            }
            m_indexError.clear();
            m_snapshotNeedsRewrite = false;
            for (const auto& volume : m_base) {
                if (!retained.contains(volume.key()))
                    Utils::log(QStringLiteral("文件索引发布 · %1 · %2 · %3 条")
                                   .arg(volume.root, volume.method).arg(volume.count));
            }
            return true;
        }
        resetDelta();
        m_indexError = QStringLiteral("新快照已保存，挂载失败");
    }
    Utils::log(QStringLiteral("文件索引刷新失败 · %1").arg(m_indexError));
    return false;
}

FileIndexer::VolumeImage FileIndexer::buildVolume(const QString& root, const QString& identity,
                                                  int limit, const QSet<QString>& exclusions)
{
    VolumeImage image;
    auto& volume = image.volume;
    volume.root = root;
    volume.identity = identity;
    const auto append = [&](const QByteArray& name, const QByteArray& path, bool dir, quint64 frn) {
        if (volume.count >= quint32(limit) || quint64(image.arena.size()) + quint64(path.size()) > UINT32_MAX)
            return false;
        const PackedDeepEntry entry{quint32(image.arena.size()), quint32(path.size()),
                                    quint32(path.size() - name.size()), quint8(dir), frn};
        image.entries.append(reinterpret_cast<const char*>(&entry), sizeof(entry));
        image.arena += path;
        ++volume.count;
        return true;
    };
    UsnIndex::VolumeHandle handle;
    UsnIndex::EnumResult enumeration;
    if (handle.open(root) && UsnIndex::enumVolumeMft(handle.vol, enumeration, true)) {
        struct DirectoryPath { QByteArray path; bool visited = false; };
        QHash<quint64, int> directories;
        QVector<DirectoryPath> directoryPaths(enumeration.frn.size());
        for (int i = 0; i < enumeration.frn.size(); ++i)
            if (enumeration.attrs[i] & FILE_ATTRIBUTE_DIRECTORY)
                directories.insert(enumeration.frn[i], i);

        const QByteArray prefix = rootPrefix(root).toUtf8();
        const auto allowed = [&](int i, const QString& name) {
            return (enumeration.frn[i] & kRecordNumberMask) != 5 && name != "." && !name.startsWith('$')
                && !exclusions.contains(name.toCaseFolded()) && !(enumeration.attrs[i] & kExcludedAttributes);
        };
        const auto nameAt = [&](int i) {
            return QString::fromUtf16(
                reinterpret_cast<const char16_t*>(enumeration.names.constData() + enumeration.nameOff[i]),
                enumeration.nameLen[i] / 2);
        };
        const auto parentFor = [&](const auto& self, quint64 frn, int remaining) -> QByteArray {
            if ((frn & kRecordNumberMask) == 5)
                return prefix;
            const int i = directories.value(frn, -1);
            if (i < 0 || remaining <= 0)
                return {};
            auto& state = directoryPaths[i];
            if (state.visited)
                return state.path;
            state.visited = true;
            const auto name = nameAt(i);
            if (allowed(i, name)) {
                const auto parent = self(self, enumeration.parent[i], remaining - 1);
                if (!parent.isEmpty())
                    state.path = parent + name.toUtf8() + '/';
            }
            return state.path;
        };
        bool capped = false;
        for (int i = 0; i < enumeration.frn.size(); ++i) {
            const auto name = nameAt(i);
            if (!allowed(i, name))
                continue;
            const auto parent = parentFor(parentFor, enumeration.parent[i], 1024);
            if (parent.isEmpty())
                continue;
            const auto utf8 = name.toUtf8();
            if (!append(utf8, parent + utf8, (enumeration.attrs[i] & FILE_ATTRIBUTE_DIRECTORY) != 0, enumeration.frn[i])) {
                capped = true;
                break;
            }
        }
        volume.method = capped ? QStringLiteral("NTFS 枚举 · 已达条目上限") : QStringLiteral("NTFS 枚举");
        if (!capped && !identity.isEmpty()) {
            volume.journalId = enumeration.journal.journalId;
            volume.nextUsn = enumeration.journal.nextUsn;
        }
    } else {
        const auto error = GetLastError();
        Utils::log(QStringLiteral("文件索引卷 %1 无法使用 NTFS 枚举 · 错误 %2").arg(root).arg(error));
        Coverage coverage;
        walkTree(root, kDirectoryDepth, exclusions, coverage, [&](const QString& name, const QString& path, bool isDir) {
            return append(name.toUtf8(), path.toUtf8(), isDir, 0);
        });
        volume.method = QStringLiteral("目录遍历");
        if (coverage.unreadable)
            volume.method += QStringLiteral(" · %1 处未能完整读取").arg(coverage.unreadable);
        if (coverage.limit)
            volume.method += QStringLiteral(" · 已达条目上限");
        if (coverage.depthLimited)
            volume.method += QStringLiteral(" · 已达遍历深度");
    }
    volume.arenaLen = quint32(image.arena.size());
    volume.updated = QDateTime::currentDateTime();
    return image;
}

bool FileIndexer::writeSnapshot(const QString& path, const QVector<VolumeImage>& images, const QSet<QString>& retained)
{
    if (images.size() > 64) {
        recordError(QStringLiteral("扫描结果超出快照格式的卷数上限"));
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        recordError(QStringLiteral("无法打开快照临时文件：%1").arg(file.errorString()));
        return false;
    }
    QByteArray header("LTDI3");
    const auto append = [&header](auto number) { header.append(reinterpret_cast<const char*>(&number), sizeof(number)); };
    const auto text = [&](const QString& string) {
        const auto bytes = string.toUtf8();
        append(quint32(bytes.size()));
        header += bytes;
    };
    const auto write = [&file](const QByteArray& bytes) { return file.write(bytes) == bytes.size(); };
    append(quint32(images.size()));
    bool ok = write(header);
    for (const auto& image : images) {
        if (!ok)
            break;
        const auto& volume = image.volume;
        header.clear();
        text(volume.root);
        text(volume.identity);
        text(volume.method);
        append(quint64(volume.updated.toMSecsSinceEpoch()));
        append(volume.journalId);
        append(volume.nextUsn);
        append(volume.count);
        append(volume.arenaLen);
        ok = image.entries.size() == qsizetype(volume.count) * kPackedEntrySize
            && image.arena.size() == volume.arenaLen && write(header) && write(image.entries) && write(image.arena);
    }
    if (!ok || !file.flush()) {
        recordError(QStringLiteral("快照写入失败：%1").arg(file.errorString()));
        return false;
    }
    return publishSnapshot(file, path, retained);
}

// ---------- 深索引：USN 增量 ----------

// 返回相对于卷的父路径，避免盘符别名或挂载点改变结果。
static QString parentPathById(HANDLE vol, quint64 frn, const QString& volumeId, const QString& root)
{
    if ((frn & kRecordNumberMask) == 5)
        return rootPrefix(root);
    FILE_ID_DESCRIPTOR id{};
    id.dwSize = sizeof(id);
    id.Type = FileIdType;
    id.FileId.QuadPart = LONGLONG(frn);
    const HANDLE parent = OpenFileById(vol, &id, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, FILE_FLAG_BACKUP_SEMANTICS);
    if (parent == INVALID_HANDLE_VALUE)
        return {};
    QString name(512, Qt::Uninitialized);
    DWORD size = GetFinalPathNameByHandleW(parent, reinterpret_cast<LPWSTR>(name.data()), DWORD(name.size()), VOLUME_NAME_GUID);
    if (size >= DWORD(name.size()) && size < 32768) {
        name.resize(size + 1);
        size = GetFinalPathNameByHandleW(parent, reinterpret_cast<LPWSTR>(name.data()), DWORD(name.size()), VOLUME_NAME_GUID);
    }
    CloseHandle(parent);
    if (!size || size >= DWORD(name.size()))
        return {};
    name.truncate(size);
    if (!name.startsWith(volumeId, Qt::CaseInsensitive))
        return {};
    return rootPrefix(root) + QDir::fromNativeSeparators(name.mid(volumeId.size()));
}

bool FileIndexer::baseContains(const MappedVol& volume, quint64 frn) const
{
    // MFT 枚举快照按记录槽位排列，槽位重用时按完整引用号区分。
    quint32 lo = 0, hi = volume.count;
    const auto* entries = static_cast<const char*>(m_mapView) + volume.entryOff;
    const quint64 slot = frn & kRecordNumberMask;
    while (lo < hi) {
        const quint32 mid = lo + (hi - lo) / 2;
        PackedDeepEntry entry;
        memcpy(&entry, entries + qsizetype(mid) * kPackedEntrySize, kPackedEntrySize);
        const quint64 current = entry.frn & kRecordNumberMask;
        if (current < slot)
            lo = mid + 1;
        else if (current > slot)
            hi = mid;
        else
            return entry.frn == frn;
    }
    return false;
}

static bool indexableParent(QString parent, const QString& root, const QSet<QString>& exclusions)
{
    if (!pathIndexable(parent.mid(rootPrefix(root).size()), exclusions))
        return false;
    while (parent.size() > root.size()) {
        const auto attrs = attributesOf(parent);
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & kExcludedAttributes))
            return false;
        parent = QFileInfo(parent).path();
    }
    return true;
}

void FileIndexer::applyChanges(const QString& key, quint64 next, const QHash<quint64, FileEntry>& changes)
{
    QWriteLocker lock(&m_lock);
    auto& delta = m_vols[key];
    const auto volume = std::find_if(m_base.cbegin(), m_base.cend(),
                                    [&](const MappedVol& v) { return v.key() == key; });
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        if (volume != m_base.cend() && baseContains(*volume, it.key()))
            delta.removed.insert(it.key());
        if (it->path.isEmpty())
            delta.added.remove(it.key());
        else
            delta.added.insert(it.key(), it.value());
    }
    delta.nextUsn = next;
    if (!changes.isEmpty()) {
        delta.updated = QDateTime::currentDateTime();
        m_lastPublished = delta.updated;
    }
}

FileIndexer::SyncResult FileIndexer::syncVolumes(bool force, bool liveOnly, int limit,
                                                 const QSet<QString>& exclusions, int hours)
{
    const QStringList roots = fixedDriveRoots();
    QVector<VolumeImage> images;
    images.reserve(roots.size());
    QSet<QString> retained;
    SyncResult result;
    bool rewrite = !m_mapView || m_snapshotNeedsRewrite || roots.size() != m_base.size();
    QStringList problems;

    for (const QString& root : roots) {
        const QString identity = volumeIdentity(root);
        const auto old = std::find_if(m_base.cbegin(), m_base.cend(), [&](const MappedVol& volume) {
            return volume.root.compare(root, Qt::CaseInsensitive) == 0;
        });
        const bool sameVolume = old != m_base.cend() && !identity.isEmpty() && old->identity == identity;
        bool rebuild = force || !sameVolume || (!liveOnly && (!old->journalId || old->count > quint32(limit)));
        if (!rebuild && old->journalId) {
            UsnIndex::VolumeHandle handle;
            if (!handle.open(root)) {
                result.live |= liveOnly && GetLastError() != ERROR_ACCESS_DENIED;
                const auto updated = old->updated;
                const bool stale = !updated.isValid() || (hours > 0 && updated.secsTo(QDateTime::currentDateTime()) >= hours * 3600);
                rebuild = !liveOnly && stale;
                if (!rebuild)
                    problems << QStringLiteral("%1 卷暂不可访问，保留快照").arg(root);
            } else {
                const auto journal = UsnIndex::queryJournal(handle.vol);
                result.live |= journal.ok || UsnIndex::checkCursor(journal, old->journalId, old->nextUsn)
                    == UsnIndex::ChangeState::Retry;
                const QString key = old->key();
                const auto prior = m_vols.constFind(key);
                quint64 cursor = prior == m_vols.cend() ? old->nextUsn : prior->nextUsn;
                constexpr int maxBatches = 4;
                for (int i = 0; i < maxBatches; ++i) {
                    const auto batch = UsnIndex::readChanges(handle.vol, journal, old->journalId, cursor);
                    if (batch.state == UsnIndex::ChangeState::Rebuild) {
                        rebuild = true;
                        break;
                    }
                    if (batch.state == UsnIndex::ChangeState::Retry) {
                        problems << QStringLiteral("%1 USN 暂时无法读取，稍后重试").arg(root);
                        break;
                    }
                    if (batch.nextUsn == cursor)
                        break;

                    QHash<quint64, UsnIndex::RawChange> latest;
                    for (const auto& record : batch.records) {
                        if ((record.frn & kRecordNumberMask) == 5)
                            continue;
                        const bool dir = (record.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        if (dir && (record.reason & (USN_REASON_RENAME_OLD_NAME | USN_REASON_RENAME_NEW_NAME))) {
                            // 目录变化会影响旧快照中整棵子树，只重建这一卷。
                            rebuild = true;
                            break;
                        }
                        latest.insert(record.frn, record);
                    }
                    if (rebuild)
                        break;
                    QHash<quint64, FileEntry> changes;
                    QHash<quint64, QString> parents;
                    const auto active = m_vols.constFind(key);
                    for (const auto& record : std::as_const(latest)) {
                        const bool deleted = (record.reason & USN_REASON_FILE_DELETE)
                            || ((record.reason & USN_REASON_RENAME_OLD_NAME) && !(record.reason & USN_REASON_RENAME_NEW_NAME));
                        const bool allowed = !deleted && !record.name.isEmpty() && !record.name.startsWith('$')
                            && !exclusions.contains(record.name.toCaseFolded()) && !(record.attrs & kExcludedAttributes);
                        const bool dir = (record.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        FileEntry entry;
                        auto parent = parents.constFind(record.parentFrn);
                        if (allowed) {
                            if (parent == parents.cend()) {
                                const auto resolved = parentPathById(handle.vol, record.parentFrn, identity, root);
                                if (resolved.isEmpty()) {
                                    rebuild = true;
                                    break;
                                }
                                parent = parents.insert(record.parentFrn,
                                    indexableParent(resolved, root, exclusions) ? resolved : QString());
                            }
                            if (!parent->isEmpty())
                                entry = {record.name, rootPrefix(*parent) + record.name, dir};
                        }
                        if (dir && !deleted && !(record.reason & USN_REASON_FILE_CREATE)) {
                            const bool baseHad = baseContains(*old, record.frn);
                            const bool indexed = active == m_vols.cend() ? baseHad
                                : active->added.contains(record.frn) || (baseHad && !active->removed.contains(record.frn));
                            if (indexed != !entry.path.isEmpty()) {
                                rebuild = true;
                                break;
                            }
                            continue;
                        }
                        changes.insert(record.frn, std::move(entry));
                    }
                    if (rebuild)
                        break;
                    applyChanges(key, batch.nextUsn, changes);
                    const auto& delta = std::as_const(m_vols).find(key).value();
                    result.changed |= !changes.isEmpty();
                    rebuild = delta.added.size() + delta.removed.size() > kDeltaLimit
                        || int(old->count) + delta.added.size() - delta.removed.size() > limit;
                    cursor = batch.nextUsn;
                    if (!rebuild && i == maxBatches - 1 && cursor < journal.nextUsn)
                        result.more = true;
                    if (rebuild || cursor == journal.nextUsn)
                        break;
                }
            }
        }

        if (rebuild) {
            auto image = buildVolume(root, identity, limit, exclusions);
            result.live |= image.volume.journalId != 0;
            result.more |= image.volume.journalId != 0;
            images.append(std::move(image));
            rewrite = true;
        } else {
            // 其他卷的数据直接从旧映射复制，快照记录的游标与该卷内容一致。
            const auto* bytes = static_cast<const char*>(m_mapView);
            images.append({*old,
                QByteArray::fromRawData(bytes + old->entryOff, qsizetype(old->count) * kPackedEntrySize),
                QByteArray::fromRawData(bytes + old->arenaOff, old->arenaLen)});
            retained.insert(old->key());
        }
    }

    if (rewrite && !writeSnapshot(Utils::dataDir() + "/deepindex.dat", images, retained)) {
        result.changed = true;
        return result;
    }
    result.changed |= rewrite;
    const QString current = problems.join(QStringLiteral(" · "));
    QWriteLocker lock(&m_lock);
    if (m_liveError != current) {
        m_liveError = current;
        result.changed = true;
        if (!current.isEmpty())
            Utils::log(QStringLiteral("文件索引部分更新 · %1").arg(current));
    }
    return result;
}

// ---------- 搜索 ----------
// 对深索引平行扫描，按名称相关度与文件类型保留每个分段的有界候选。
// 只对可能命中的项解码，合并时使用路径去重和固定排序。
namespace {

struct DeepCand {
    const char* path = nullptr;   // 指向映射视图里的路径 UTF-8 本体（不拷贝）
    int len = 0;                  // 路径字节数
    int nameStart = 0;            // 文件名在 UTF-8 路径里的字节偏移
    int nameSize = 0;             // 老写法算出来的名字 QString 长度
    bool isDir = false;
    bool astral = false;          // 路径里有 4 字节 UTF-8 序列
};

// UTF-8 字节数 → UTF-16 单元数（码点数 + 每个星平面字符再多算一个）
int utf16LenOf(const char* p, int n, bool* astral)
{
    int units = 0;
    bool has4 = false;
    for (int i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if ((c & 0xC0) == 0x80)
            continue;                       // 续字节不另算
        ++units;
        if (c >= 0xF0) { has4 = true; i += 3; }
        else if (c >= 0xE0) i += 2;
        else if (c >= 0xC0) i += 1;
    }
    if (astral)
        *astral = has4;
    return units;
}

bool deepLess(const DeepCand& a, const DeepCand& b)
{
    if (a.nameSize != b.nameSize)
        return a.nameSize < b.nameSize;
    if (a.astral || b.astral)
        return QString::fromUtf8(a.path, a.len) < QString::fromUtf8(b.path, b.len);
    const int n = qMin(a.len, b.len);
    const int c = n ? memcmp(a.path, b.path, size_t(n)) : 0;
    if (c != 0)
        return c < 0;
    return a.len < b.len;
}

// 桶按"好的在前"排着，满了就跟最差那条比，比它好才挤进去
void pushBounded(QVector<DeepCand>& v, const DeepCand& c, int cap)
{
    if (v.size() >= cap) {
        if (!deepLess(c, v.last()))
            return;
        v.removeLast();
    }
    int i = 0;
    while (i < v.size() && deepLess(v[i], c))
        ++i;
    v.insert(i, c);
}

bool quickLess(const FileEntry& a, const FileEntry& b)
{
    if (a.name.size() != b.name.size())
        return a.name.size() < b.name.size();
    return a.path < b.path;
}

void pushQuick(QVector<const FileEntry*>& v, const FileEntry& e, int cap)
{
    if (v.size() >= cap) {
        if (!quickLess(e, *v.last()))
            return;
        v.removeLast();
    }
    int i = 0;
    while (i < v.size() && quickLess(*v[i], e))
        ++i;
    v.insert(i, &e);
}

// 在 [hay,hayLen) 里找 ne（ASCII 大小写无关、其余字节按原样比），返回首次下标。
int findCi(const char* hay, int hayLen, const char* ne, int neLen)
{
    if (neLen == 0)
        return 0;
    if (neLen > hayLen)
        return -1;
    const int last = hayLen - neLen;
    const char c0 = ne[0];
    const bool alpha = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
    int i = 0;
    while (i <= last) {
        const size_t span = size_t(last - i + 1);
        const char* hit = nullptr;
        if (alpha) {
            const char* p1 = static_cast<const char*>(memchr(hay + i, c0 | 0x20, span));
            const char* p2 = static_cast<const char*>(memchr(hay + i, c0 & ~0x20, span));
            if (!p1 && !p2)
                return -1;
            hit = (!p2 || (p1 && p1 < p2)) ? p1 : p2;
        } else {
            hit = static_cast<const char*>(memchr(hay + i, c0, span));
            if (!hit)
                return -1;
        }
        i = int(hit - hay);
        int j = 1;
        for (; j < neLen; ++j)
            if (tolower(static_cast<unsigned char>(hit[j]))
                != tolower(static_cast<unsigned char>(ne[j])))
                break;
        if (j == neLen)
            return i;
        ++i;
    }
    return -1;
}

bool mayMatch(const char* bytes, int size, const FileQuery& query)
{
    if (query.probe.isEmpty() || findCi(bytes, size, query.probe.constData(), int(query.probe.size())) >= 0)
        return true;
    // 含 Unicode 的候选仍须交给 Qt 折叠大小写，例如 É 或开尔文符号。
    return std::any_of(bytes, bytes + size, [](unsigned char c) { return c >= 0x80; });
}

// 一段深索引条目（某个卷的 [from,to)），工作线程按段领活
struct Seg {
    quint32 vol;
    quint32 from;
    quint32 to;
};

} // namespace

QVector<FileEntry> FileIndexer::search(const QString& query, int limit) const
{
    return search(query, limit, 0);
}

QVector<FileEntry> FileIndexer::search(const QString& query, int limit, int reserveFolders) const
{
    return searchPage(query, limit, reserveFolders).entries;
}

FileIndexer::SearchPage FileIndexer::searchPage(const QString& query, int limit, int reserveFolders) const
{
    return searchPage(query, limit, reserveFolders, {});
}

FileIndexer::TypeExpression FileIndexer::typeExpression(const QString& query)
{
    TypeExpression result{query, {}};
    if (WebShortcuts::looksLikeUrl(query))
        return result;
    auto tokens = queryTokens(query);
    if (tokens.size() >= 2 && !tokens.last().quoted && !tokens[tokens.size() - 2].quoted
        && tokens[tokens.size() - 2].value == QLatin1String("|")) {
        if (const auto* type = FileFilters::find(tokens.last().value)) {
            result.types << type->id;
            result.remainder.truncate(tokens[tokens.size() - 2].begin);
            tokens.resize(tokens.size() - 2);
        }
    }
    for (auto it = tokens.crbegin(); it != tokens.crend(); ++it) {
        if (QStringView(query).sliced(it->begin, it->end - it->begin).startsWith(u"type:", Qt::CaseInsensitive)) {
            if (const auto* type = FileFilters::find(it->value.mid(5))) {
                result.types.prepend(type->id);
                result.remainder.remove(it->begin, it->end - it->begin);
            }
        }
    }
    result.remainder = result.remainder.trimmed();
    return result;
}

FileIndexer::SearchPage FileIndexer::searchPage(const QString& query, int limit, int reserveFolders,
                                                const QString& defaultType, bool interpretFilters) const
{
    QVector<FileEntry> res, dirs;
    const FileQuery q(query.trimmed(), defaultType, interpretFilters);
    if (!q.valid || limit <= 0)
        return {};
    const int cap = 2 * (limit + 1);

    QReadLocker lock(&m_lock);

    // ---- 快索引（source 0）：本来就是 QString，不物化新东西 ----
    QVector<const FileEntry*> qb[kFileBucketCount], ab[kFileBucketCount];
    const auto addQuick = [&](QVector<const FileEntry*>* target, const FileEntry& entry) {
        const int bucket = fileBucket(entry.name, entry.path, q, entry.isDir);
        if (bucket >= 0)
            pushQuick(target[bucket], entry, cap);
    };
    for (const FileEntry& e : m_entries)
        addQuick(qb, e);

    QVector<const VolRuntime*> deltas;
    deltas.reserve(m_base.size());
    for (const auto& v : m_base) {
        auto delta = m_vols.constFind(v.key());
        deltas.append(delta == m_vols.cend() ? nullptr : &delta.value());
        if (delta != m_vols.cend())
            for (const auto& entry : delta->added)
                addQuick(ab, entry);
    }

    // ---- 深索引（source 1）：映射快照分段并行 + 增量新增 ----
    QVector<DeepCand> db[kFileBucketCount];
    quint64 total = 0;
    for (const MappedVol& v : m_base)
        total += v.count;
    if (total > 0) {
        unsigned hw = std::thread::hardware_concurrency();
        int threads = int(hw > 0 ? hw : 4);
        if (threads > 8)
            threads = 8;                       // 再多就是抢内存带宽，不涨

        QVector<Seg> segs;
        const quint32 chunk = quint32(qMax<qint64>(8192, qint64(total / (threads * 8)) + 1));
        for (quint32 vi = 0; vi < quint32(m_base.size()); ++vi) {
            const quint32 cnt = m_base[vi].count;
            for (quint32 from = 0; from < cnt; from += chunk)
                segs.append({vi, from, qMin(cnt, from + chunk)});
        }
        // 每个工作线程自己的名称相关度×类型桶（slot[线程*桶数+分数]），最后再并起来
        // （并起来仍等价，见上面①）。用扁平 vector 而不是本地结构体数组：MSVC
        // 对"本地类型 + lambda 捕获 + 范围 for"这套组合会报看不懂的错。
        std::vector<QVector<DeepCand>> slot(size_t(threads) * kFileBucketCount);
        std::atomic<quint32> next {0};
        const auto work = [&](int t) {
            QVector<DeepCand>* me = &slot[size_t(t) * kFileBucketCount];
            for (;;) {
                const quint32 k = next.fetch_add(1);
                if (k >= quint32(segs.size()))
                    return;
                const Seg& sg = segs[int(k)];
                const MappedVol& v = m_base[int(sg.vol)];
                const char* entries = static_cast<const char*>(m_mapView) + v.entryOff;
                const char* arena = static_cast<const char*>(m_mapView) + v.arenaOff;
                const auto* delta = deltas.at(sg.vol);
                for (quint32 i = sg.from; i < sg.to; ++i) {
                    PackedDeepEntry de;
                    memcpy(&de, entries + qint64(i) * kPackedEntrySize, kPackedEntrySize);
                    if (delta && delta->removed.contains(de.frn))
                        continue;
                    if (de.nameStart >= de.len || quint64(de.offset) + de.len > v.arenaLen)
                        continue;
                    const int nameLen = int(de.len) - int(de.nameStart);
                    const char* path = arena + de.offset;
                    const char* nameStart = path + de.nameStart;
                    if (!mayMatch(q.probePath ? path : nameStart, q.probePath ? int(de.len) : nameLen, q))
                        continue;
                    const auto name = QString::fromUtf8(nameStart, nameLen);
                    const bool directory = de.isDir != 0;
                    const int bucket = fileBucket(name, q.paths.isEmpty() ? QString() : QString::fromUtf8(path, de.len),
                                                  q, directory);
                    if (bucket < 0)
                        continue;
                    bool astral = false;
                    utf16LenOf(path, de.len, &astral);
                    pushBounded(me[bucket], {path, int(de.len), int(de.nameStart), int(name.size()), directory, astral}, cap);
                }
            }
        };
        std::vector<std::thread> pool;
        pool.reserve(size_t(threads));
        for (int t = 0; t < threads; ++t)
            pool.emplace_back([&, t] { work(t); });
        for (std::thread& th : pool)
            th.join();
        for (size_t i = 0; i < slot.size(); ++i)
            for (const DeepCand& c : slot[i])
                pushBounded(db[int(i % kFileBucketCount)], c, cap);
    }

    // 先快索引及已应用增量，再同一分桶内的基础快照。
    QSet<QString> seen;
    const auto emitHit = [&](FileEntry entry) {
        auto& out = entry.isDir ? dirs : res;
        if (out.size() > limit)
            return;
        const auto key = QDir::fromNativeSeparators(entry.path).toCaseFolded();
        if (seen.contains(key))
            return;
        seen.insert(key);
        out.append(std::move(entry));
    };
    for (int score = 0; score < kFileBucketCount; ++score) {
        for (const auto* entry : qb[score])
            emitHit(*entry);
        for (const auto* entry : ab[score])
            emitHit(*entry);
        for (const auto& candidate : db[score])
            emitHit({QString::fromUtf8(candidate.path + candidate.nameStart, candidate.len - candidate.nameStart),
                     QString::fromUtf8(candidate.path, candidate.len), candidate.isDir});
    }
    const bool hasMore = res.size() + dirs.size() > limit;
    const auto reserved = qMin<qsizetype>(qBound(0, reserveFolders, limit), dirs.size());
    if (res.size() > limit - reserved)
        res.resize(limit - reserved);
    for (const FileEntry& entry : std::as_const(dirs)) {
        if (res.size() == limit)
            break;
        res.append(entry);
    }
    return {std::move(res), hasMore};
}

bool FileIndexer::searchSelftest()
{
    FileIndexer fixture;
    const QString base = QStringLiteral("D:/中文多级目录/创作工具箱/");
    for (int i = 0; i < 12; ++i)
        fixture.m_entries.append({QStringLiteral("创作%1.txt").arg(i), base + QString::number(i) + ".txt", false});
    fixture.m_entries.append({QStringLiteral("创作目录"), base + QStringLiteral("创作目录"), true});
    const QString path = base + QStringLiteral("创作灵感🎵.wav");
    const auto utf8 = path.toUtf8();
    const auto name = QFileInfo(path).fileName();
    MappedVol volume;
    volume.root = QStringLiteral("D:/");
    fixture.m_base.append(volume);
    auto& delta = fixture.m_vols[volume.key()];
    delta.added.insert(1, {name, path, false});
    const auto incremental = fixture.search(QStringLiteral("创作灵感"), 8);
    bool ok = incremental.size() == 1 && incremental[0].name == name && incremental[0].path == path;
    const PackedDeepEntry packed{0, quint32(utf8.size()), quint32(utf8.size() - name.toUtf8().size()), 0, 1};
    QByteArray snapshot(reinterpret_cast<const char*>(&packed), kPackedEntrySize);
    snapshot.append(utf8);
    delta.added.clear();
    fixture.m_base.clear();
    fixture.m_mapView = snapshot.data();
    volume.count = 1;
    volume.arenaOff = kPackedEntrySize;
    volume.arenaLen = utf8.size();
    fixture.m_base.append(volume);
    const auto mapped = fixture.search(QStringLiteral("创作灵感"), 8);
    ok = ok && mapped.size() == 1 && mapped[0].name == name && mapped[0].path == path;
    const auto combined = fixture.search(QStringLiteral("创作"), 8, 2);
    ok = ok && combined.size() == 8 && std::any_of(combined.begin(), combined.end(),
        [](const FileEntry& entry) { return entry.isDir; });
    const auto preview = fixture.searchPage(QStringLiteral("创作"), 8, 2);
    const auto full = fixture.searchPage(QStringLiteral("创作"), 40);
    ok = ok && preview.hasMore && preview.entries.size() == 8
         && !full.hasMore && full.entries.size() == 14;
    const auto addFile = [&delta](const QString& path) {
        delta.added.insert(delta.added.size() + 100, {QFileInfo(path).fileName(), path, false});
    };
    const QString unicode = QStringLiteral("D:/资料 库/École.txt");
    const QString folded = QStringLiteral("D:/其他/école.txt");
    addFile(unicode);
    fixture.m_entries.append({QStringLiteral("École.txt"), unicode, false});
    fixture.m_entries.append({QStringLiteral("école.txt"), folded, false});
    addFile(QStringLiteral("D:/资料 库/项目周报-报告.pdf"));
    addFile(QStringLiteral("D:/资料 库/项目周报-报告.txt"));
    addFile(QStringLiteral("D:/资料 库/项目周报备份报告.pdf"));
    for (int i = 0; i < 12; ++i)
        addFile(QStringLiteral("D:/bin/report.txt-helper-%1.exe").arg(i));
    addFile(QStringLiteral("D:/docs/report.txt"));
    const auto unicodeHits = fixture.search(QStringLiteral("école"), 8);
    const auto pathHits = fixture.search(QStringLiteral("path:\"资料 库\" name:école.txt"), 8);
    const auto words = fixture.search(QStringLiteral("项目 报告 ext:pdf"), 8);
    const auto phrase = fixture.search(QStringLiteral("\"周报-报告\" ext:pdf"), 8);
    const auto exact = fixture.search(QStringLiteral("report.txt"), 8);
    ok = ok && unicodeHits.size() == 2 && pathHits.size() == 1 && pathHits.first().path == unicode
        && words.size() == 2 && phrase.size() == 1 && phrase.first().name == QStringLiteral("项目周报-报告.pdf")
        && !exact.isEmpty() && exact.first().name == QStringLiteral("report.txt")
        && fixture.search(QStringLiteral("name:\"创作灵感🎵.wav\""), 8).size() == 1;
    addFile(QStringLiteral("D:/旅行/旅行照片.PNG"));
    addFile(QStringLiteral("D:/旅行/旅行照片.jpg"));
    addFile(QStringLiteral("D:/旅行/旅行录像.MP4"));
    addFile(QStringLiteral("D:/旅行/旅行备份.tar.GZ"));
    addFile(QStringLiteral("D:/旅行/旅行快捷方式.lnk"));
    fixture.m_entries.append({QStringLiteral("旅行目录.png"), QStringLiteral("D:/旅行/旅行目录.png"), true});
    const auto images = fixture.search(QStringLiteral("旅行 | 图片"), 8);
    const auto dir = fixture.search(QStringLiteral("旅行 type:wjj"), 8);
    const auto explicitExt = fixture.search(QStringLiteral("旅行 ext:PNG;jpg;mp4"), 8);
    const auto pipeExt = fixture.search(QStringLiteral("旅行 png|jpg|mp4"), 8);
    ok = ok && images.size() == 2 && explicitExt.size() == 3 && pipeExt.size() == 3
        && dir.size() == 1 && dir.first().isDir
        && fixture.search(QStringLiteral("type:audio"), 8).size() == 1
        && fixture.search(QStringLiteral("旅行 type:ysb ext:tar.gz"), 8).size() == 1
        && fixture.search(QStringLiteral("旅行 path:D:/旅行 type:tp ext:jpg"), 8).size() == 1
        && fixture.search(QStringLiteral("旅行 type:pic type:video"), 8).isEmpty()
        && fixture.search(QStringLiteral("旅行 name:旅行快捷方式.lnk type:exe"), 8).isEmpty()
        && fixture.search(QStringLiteral("旅行 name:旅行快捷方式.lnk type:file"), 8).size() == 1
        && fixture.search(QStringLiteral("旅行 \"png|jpg|mp4\""), 8).isEmpty()
        && fixture.search(QStringLiteral("旅行 png|unknown"), 8).isEmpty()
        && typeExpression(QStringLiteral("https://example.invalid/?f=jpg|png")).types.isEmpty()
        && typeExpression(QStringLiteral("\"type:pic\"")).types.isEmpty()
        && typeExpression(QStringLiteral("旅行 type:tp | video")).remainder == QStringLiteral("旅行");
    // 测试借用内存，不交给 Windows 的映射释放接口。
    fixture.m_mapView = nullptr;
    fixture.m_base.clear();
    return ok;
}

bool FileIndexer::snapshotSelftest()
{
    const QTemporaryDir directory;
    if (!directory.isValid())
        return false;
    const QString path = directory.filePath(QStringLiteral("fixture.dat"));
    FileIndexer fixture;
    const auto publish = [&](const QByteArray& name, bool valid = true) {
        const QByteArray root("T:/");
        const QByteArray full = root + name;
        QByteArray data("LTDI2");
        const auto append = [&data](const auto& value) {
            data.append(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        append(quint32(1));
        append(quint32(root.size()));
        data += root;
        append(quint64(0));
        append(quint64(0));
        append(quint32(1));
        append(quint32(full.size()));
        append(PackedDeepEntry{0, quint32(full.size()), quint32(root.size()), 0, 1});
        if (valid)
            data += full;
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.flush()
            && fixture.publishSnapshot(file, path);
    };
    if (!publish("old.txt") || fixture.search(QStringLiteral("old.txt"), 8).size() != 1)
        return false;
    const auto stamp = fixture.m_lastPublished;
    const auto native = QDir::toNativeSeparators(path);
    const HANDLE competing = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()),
        GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (competing == INVALID_HANDLE_VALUE)
        return false;
    const bool rejected = !publish("blocked.txt");
    CloseHandle(competing);
    if (!rejected || fixture.m_lastPublished != stamp || fixture.m_indexError.isEmpty()
        || fixture.search(QStringLiteral("old.txt"), 8).size() != 1)
        return false;
    fixture.m_vols[fixture.m_base.first().key()].removed.insert(1);
    std::atomic<bool> consistent = true;
    std::thread reader([&] {
        for (int i = 0; i < 12; ++i) {
            const auto hits = fixture.search(QStringLiteral(".txt"), 8);
            if (!hits.isEmpty() && (hits.size() != 1 || hits.first().name != QStringLiteral("new.txt")))
                consistent = false;
        }
    });
    const bool replaced = publish("new.txt");
    reader.join();
    if (!replaced || !consistent || !fixture.m_vols.isEmpty()
        || fixture.search(QStringLiteral("new.txt"), 8).size() != 1)
        return false;
    {
        FileIndexer restarted;
        if (!restarted.mapSnapshot(path) || restarted.search(QStringLiteral("new.txt"), 8).size() != 1)
            return false;
    }
    return !publish("broken.txt", false) && fixture.m_mapView == nullptr
        && fixture.m_indexError.contains(QStringLiteral("挂载失败"))
        && publish("recovered.txt") && fixture.search(QStringLiteral("recovered.txt"), 8).size() == 1;
}

bool FileIndexer::directorySelftest()
{
    const QTemporaryDir base;
    if (!base.isValid())
        return false;
    const QString scope = base.filePath(QStringLiteral("target/work"));
    const QString staging = base.filePath(QStringLiteral("incoming"));
    const auto write = [](const QString& path) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write("sample") == 6;
    };
    if (!QDir().mkpath(scope + "/omit") || !QDir().mkpath(staging + "/nested")
        || !write(scope + "/initial.txt") || !write(scope + "/omit/excluded.txt")
        || !write(staging + "/nested/incoming.txt"))
        return false;

    FileIndexer fixture;
    const QVector<QuickRoot> roots{{scope, kDirectoryDepth, true}};
    const QSet<QString> exclusions{QStringLiteral("target"), QStringLiteral("omit")};
    fixture.startWatchers(roots, exclusions);
    const auto has = [&fixture](const QString& name, const QString& path) {
        const auto hits = fixture.search(name, 8);
        return std::any_of(hits.cbegin(), hits.cend(), [&](const FileEntry& entry) {
            return entry.path == path;
        });
    };
    const auto until = [](const auto& condition) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000) {
            if (condition())
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        return false;
    };
    if (!has(QStringLiteral("initial.txt"), scope + "/initial.txt")
        || !fixture.search(QStringLiteral("excluded.txt"), 8).isEmpty()
        || !QDir().rename(staging, scope + "/incoming")
        || !until([&] { return has(QStringLiteral("incoming.txt"), scope + "/incoming/nested/incoming.txt"); })
        || !QDir().rename(scope + "/incoming", scope + "/renamed")
        || !until([&] {
            return has(QStringLiteral("incoming.txt"), scope + "/renamed/nested/incoming.txt")
                && !has(QStringLiteral("incoming.txt"), scope + "/incoming/nested/incoming.txt");
        }))
        return false;

    fixture.stopWatchers();
    if (!QDir().rename(scope, scope + "-offline"))
        return false;
    fixture.rebuildQuickSync(roots, exclusions);
    if (!has(QStringLiteral("initial.txt"), scope + "/initial.txt")
        || !fixture.indexStatus(true).contains(QStringLiteral("暂不可访问")))
        return false;
    if (!QDir().rename(scope + "-offline", scope))
        return false;
    fixture.rebuildQuickSync(roots, exclusions);
    Coverage coverage;
    int remaining = 1;
    const bool available = walkTree(scope, kDirectoryDepth, exclusions, coverage,
        [&](const QString&, const QString&, bool) { return remaining-- > 0; });
    return available && coverage.limit && fixture.search(QStringLiteral("excluded.txt"), 8).isEmpty()
        && has(QStringLiteral("incoming.txt"), scope + "/renamed/nested/incoming.txt")
        && !fixture.indexStatus(true).contains(QStringLiteral("暂不可访问"));
}

bool FileIndexer::incrementalSelftest()
{
    if (!UsnIndex::journalSelftest())
        return false;
    const QTemporaryDir base;
    if (!base.isValid())
        return false;
    const QString path = base.filePath(QStringLiteral("volumes.dat"));
    constexpr quint64 fileId = 0x0001000000000042ull;
    constexpr quint64 reusedId = 0x0002000000000042ull;
    const auto image = [&](const QString& root, const QString& identity, const QString& name, quint64 checkpoint) {
        VolumeImage result;
        result.volume.root = root;
        result.volume.identity = identity;
        result.volume.method = QStringLiteral("测试卷");
        result.volume.updated = QDateTime::currentDateTime();
        result.volume.count = 1;
        result.volume.journalId = 20;
        result.volume.nextUsn = checkpoint;
        result.arena = (root + name).toUtf8();
        result.volume.arenaLen = result.arena.size();
        const PackedDeepEntry entry{0, result.volume.arenaLen, quint32(root.toUtf8().size()), 0, fileId};
        result.entries.append(reinterpret_cast<const char*>(&entry), sizeof(entry));
        return result;
    };
    const auto first = image(QStringLiteral("T:/"), QStringLiteral("卷甲"), QStringLiteral("first.txt"), 100);
    const auto second = image(QStringLiteral("U:/"), QStringLiteral("卷乙"), QStringLiteral("second.txt"), 120);
    FileIndexer fixture;
    if (!fixture.writeSnapshot(path, {first, second}, {}))
        return false;
    const auto matches = [&](const QString& query, const QString& expected) {
        const auto hits = fixture.search(query, 8);
        return hits.size() == 1 && hits.first().path == expected;
    };
    const auto a = first.volume.key();
    const auto b = second.volume.key();
    fixture.applyChanges(a, 110, {{reusedId, {}}});
    if (!matches("first.txt", "T:/first.txt") || !matches("second.txt", "U:/second.txt"))
        return false;
    const QHash<quint64, FileEntry> rename{{fileId, {"renamed.txt", "U:/renamed.txt", false}}};
    fixture.applyChanges(b, 130, rename);
    fixture.applyChanges(b, 130, rename);
    fixture.applyChanges(a, 125, {{fileId, {}}, {reusedId, {"new.txt", "T:/new.txt", false}}});
    if (fixture.deepCount() != 2 || !matches("new.txt", "T:/new.txt") || !matches("renamed.txt", "U:/renamed.txt")
        || !fixture.search("second.txt", 8).isEmpty())
        return false;

    const auto swapped = image(QStringLiteral("T:/"), QStringLiteral("卷丙"), QStringLiteral("swapped.txt"), 200);
    if (!fixture.writeSnapshot(path, {swapped, second}, {b}) || !matches("swapped.txt", "T:/swapped.txt")
        || !matches("renamed.txt", "U:/renamed.txt") || fixture.m_vols.contains(a)
        || fixture.m_vols.value(b).nextUsn != 130)
        return false;
    fixture.unmapSnapshot();
    fixture.resetDelta();
    if (!fixture.mapSnapshot(path) || fixture.m_base.last().nextUsn != 120 || !matches("second.txt", "U:/second.txt"))
        return false;
    fixture.verifyCachedVolumes();
    return fixture.m_snapshotNeedsRewrite && fixture.search("second.txt", 8).isEmpty()
        && fixture.search("swapped.txt", 8).isEmpty();
}

// ---------- 快索引实时监听 ----------

void FileIndexer::startWatchers(const QVector<QuickRoot>& roots, const QSet<QString>& exclusions)
{
    stopWatchers();
    auto ctx = std::make_unique<WatchCtx>();
    ctx->scanRoots = roots;
    ctx->exclusions = exclusions;
    ctx->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ctx->stopEvent) {
        const QString home = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
        for (const auto& scope : roots) {
            if (ctx->roots.size() == MAXIMUM_WAIT_OBJECTS - 1)
                break;
            if (!scope.explicitRoot && scope.dir.compare(home, Qt::CaseInsensitive) == 0)
                continue;
            auto root = std::make_unique<WatchRoot>();
            root->scope = scope;
            root->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!root->event)
                continue;
            root->open();
            ctx->roots.push_back(std::move(root));
        }
    }
    // 先挂通知，再扫目录，扫描期间的变更会排在通知缓冲区里。
    rebuildQuickSync(roots, exclusions);
    if (!ctx->roots.empty()) {
        auto* context = ctx.release();
        m_watchCtx = context;
        context->thread = std::thread([this, context] { watcherLoop(context); });
    }
}

void FileIndexer::stopWatchers()
{
    auto* ctx = static_cast<WatchCtx*>(std::exchange(m_watchCtx, nullptr));
    if (!ctx)
        return;
    SetEvent(ctx->stopEvent);
    ctx->thread.join();
    delete ctx;
}

void FileIndexer::watcherLoop(void* ctxPtr)
{
    auto& ctx = *static_cast<WatchCtx*>(ctxPtr);
    for (;;) {
        QVector<HANDLE> handles{ctx.stopEvent};
        QVector<WatchRoot*> active;
        for (auto& root : ctx.roots) {
            if (root->dir != INVALID_HANDLE_VALUE) {
                active.append(root.get());
                handles.append(root->event);
            }
        }
        const DWORD wait = WaitForMultipleObjects(DWORD(handles.size()), handles.data(), FALSE, 10000);
        if (wait == WAIT_OBJECT_0)
            return;
        if (wait == WAIT_TIMEOUT) {
            bool reopened = false;
            for (auto& root : ctx.roots)
                if (root->dir == INVALID_HANDLE_VALUE)
                    reopened |= root->open();
            if (reopened)
                rebuildQuickSync(ctx.scanRoots, ctx.exclusions);
            continue;
        }
        const DWORD i = wait - WAIT_OBJECT_0 - 1;
        if (i >= DWORD(active.size()))
            return;
        auto& root = *active[i];
        DWORD bytes = 0;
        bool rescan = false;
        bool connected = true;
        QVector<QPair<DWORD, QString>> events;
        if (!GetOverlappedResult(root.dir, &root.ov, &bytes, FALSE)) {
            rescan = true;
            connected = GetLastError() == ERROR_NOTIFY_ENUM_DIR;
        } else if (bytes == 0) {
            rescan = true;
        } else {
            constexpr DWORD nameOffset = offsetof(FILE_NOTIFY_INFORMATION, FileName);
            const char* data = root.buffer.constData();
            for (DWORD off = 0; bytes - off >= nameOffset;) {
                const auto& item = *reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(data + off);
                if (item.FileNameLength > bytes - off - nameOffset || item.FileNameLength % sizeof(WCHAR)) {
                    rescan = true;
                    break;
                }
                const auto name = QString::fromWCharArray(item.FileName, item.FileNameLength / sizeof(WCHAR));
                events.append({item.Action, rootPrefix(root.scope.dir) + QDir::fromNativeSeparators(name)});
                if (!item.NextEntryOffset)
                    break;
                if (item.NextEntryOffset < nameOffset || item.NextEntryOffset > bytes - off) {
                    rescan = true;
                    break;
                }
                off += item.NextEntryOffset;
            }
        }
        if (!connected || !root.arm()) {
            root.disconnect();
            rescan = true;
        }
        if (rescan) {
            rebuildQuickSync(ctx.scanRoots, ctx.exclusions);
            continue;
        }
        for (const auto& [action, path] : std::as_const(events)) {
            if (action == FILE_ACTION_ADDED || action == FILE_ACTION_RENAMED_NEW_NAME)
                watcherApplyAdd(path, root.scope, ctx.exclusions);
            else if (action == FILE_ACTION_REMOVED || action == FILE_ACTION_RENAMED_OLD_NAME)
                watcherApplyRemove(path);
        }
    }
}

void FileIndexer::rebuildQuickSync(const QVector<QuickRoot>& roots, const QSet<QString>& exclusions)
{
    QVector<FileEntry> quick;
    quick.reserve(8192);
    QSet<QString> seen;
    QStringList status;
    const auto add = [&](const QString& name, const QString& path, bool isDir) {
        const auto key = path.toCaseFolded();
        if (seen.contains(key))
            return true;
        if (quick.size() == kQuickLimit)
            return false;
        seen.insert(key);
        quick.append({name, path, isDir});
        return true;
    };
    for (const auto& root : roots) {
        Coverage coverage;
        const bool available = walkTree(root.dir, root.depth, exclusions, coverage, add);
        if (available && root.explicitRoot)
            coverage.limit |= !add(QFileInfo(root.dir).fileName(), root.dir, true);
        if (!available && root.explicitRoot) {
            const auto prefix = rootPrefix(root.dir);
            const QReadLocker lock(&m_lock);
            for (const auto& entry : m_entries) {
                if ((entry.path.startsWith(prefix, Qt::CaseInsensitive)
                     || entry.path.compare(root.dir, Qt::CaseInsensitive) == 0)
                    && !add(entry.name, entry.path, entry.isDir)) {
                    coverage.limit = true;
                    break;
                }
            }
            status << QStringLiteral("%1 · 暂不可访问，保留已有结果").arg(root.dir);
        } else if (root.explicitRoot) {
            status << QStringLiteral("%1 · 附加目录").arg(root.dir);
        }
        if (coverage.unreadable && available)
            status << QStringLiteral("%1 · %2 处未能完整读取").arg(root.dir).arg(coverage.unreadable);
        if (coverage.depthLimited && root.explicitRoot)
            status << QStringLiteral("%1 · 已达遍历深度").arg(root.dir);
        if (coverage.limit) {
            status << QStringLiteral("快索引已达 %1 条上限").arg(kQuickLimit);
            break;
        }
    }
    bool statusChanged = false;
    {
        QWriteLocker lock(&m_lock);
        m_entries = std::move(quick);
        statusChanged = status != m_directoryStatus;
        m_directoryStatus = std::move(status);
    }
    if (statusChanged)
        emit directoryStatusChanged();
}

void FileIndexer::watcherApplyAdd(const QString& path, const QuickRoot& root, const QSet<QString>& exclusions)
{
    const auto prefix = rootPrefix(root.dir);
    const QString relative = path.mid(prefix.size());
    const int depth = root.depth - relative.count('/');
    if (depth < 0 || !pathIndexable(relative, exclusions))
        return;
    const DWORD attributes = attributesOf(path);
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & kExcludedAttributes))
        return;
    QString ancestor = QFileInfo(path).path();
    while (ancestor.size() > root.dir.size()) {
        const auto attr = attributesOf(ancestor);
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & kExcludedAttributes))
            return;
        ancestor = QFileInfo(ancestor).path();
    }
    const bool isDir = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    QVector<FileEntry> added{{QFileInfo(path).fileName(), path, isDir}};
    Coverage coverage;
    if (isDir) {
        walkTree(path, depth - 1, exclusions, coverage, [&](const QString& name, const QString& child, bool dir) {
            if (added.size() == kQuickLimit)
                return false;
            added.append({name, child, dir});
            return true;
        });
    }
    bool capped = coverage.limit;
    bool changedStatus = false;
    {
        QWriteLocker lock(&m_lock);
        QSet<QString> seen;
        if (added.size() > 1) {
            seen.reserve(m_entries.size());
            for (const auto& entry : std::as_const(m_entries))
                seen.insert(entry.path.toCaseFolded());
        } else {
            for (const auto& entry : std::as_const(m_entries))
                if (entry.path.compare(path, Qt::CaseInsensitive) == 0)
                    return;
        }
        for (auto& entry : added) {
            if (seen.contains(entry.path.toCaseFolded()))
                continue;
            if (m_entries.size() == kQuickLimit) {
                capped = true;
                break;
            }
            m_entries.append(std::move(entry));
        }
        const auto limit = QStringLiteral("快索引已达 %1 条上限").arg(kQuickLimit);
        if (capped && !m_directoryStatus.contains(limit)) {
            m_directoryStatus << limit;
            changedStatus = true;
        }
    }
    if (changedStatus)
        emit directoryStatusChanged();
}

void FileIndexer::watcherApplyRemove(const QString& path)
{
    const QString prefix = rootPrefix(path);
    QWriteLocker lock(&m_lock);
    m_entries.erase(std::remove_if(m_entries.begin(), m_entries.end(), [&](const FileEntry& entry) {
        return entry.path.compare(path, Qt::CaseInsensitive) == 0
            || entry.path.startsWith(prefix, Qt::CaseInsensitive);
    }), m_entries.end());
}
