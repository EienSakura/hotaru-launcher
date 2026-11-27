#include "FileIndexer.h"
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
#include <QRegularExpression>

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

struct FileQuery {
    QStringList words;
    QStringList paths;
    QStringList extensions;
    QString exact;
    QString literalName;
    QByteArray probe;
    bool probePath = false;
    bool valid = true;

    explicit FileQuery(const QString& input)
    {
        QString token;
        bool quoted = false;
        for (const QChar ch : input) {
            if (ch == '"') {
                quoted = !quoted;
            } else if (ch.isSpace() && !quoted) {
                add(token);
                token.clear();
            } else {
                token += ch;
            }
        }
        add(token);
        valid &= !words.isEmpty() || !paths.isEmpty() || !extensions.isEmpty() || !exact.isEmpty();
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

    void add(const QString& token)
    {
        if (token.isEmpty())
            return;
        QString term = token.toCaseFolded();
        if (term.startsWith("ext:")) {
            term.remove(0, 4);
            if (term.startsWith('.'))
                term.remove(0, 1);
            valid &= !term.isEmpty();
            extensions << term;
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
            [&](const QString& ext) { return suffix == ext; })))
        return -1;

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
    for (const MappedVol& v : m_base)
        n += int(v.count);
    n -= m_removed.size();
    n += m_add.size();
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
    return m_deepEnabled && (m_mapView || mapSnapshot(Utils::dataDir() + "/deepindex.dat"));
}

QString FileIndexer::indexStatus(bool includeVolumes) const
{
    QReadLocker lock(&m_lock);
    QStringList lines;
    if (m_running.loadRelaxed())
        lines << QStringLiteral("正在更新文件索引");
    if (!m_deepEnabled)
        lines << QStringLiteral("深索引已关闭，使用快索引");
    else if (!m_indexError.isEmpty())
        lines << (m_mapView ? QStringLiteral("保留上次快照") : QStringLiteral("仅快索引可用"))
                 + QStringLiteral(" · ") + m_indexError;
    else if (m_mapView)
        lines << QStringLiteral("文件索引已就绪");
    else
        lines << QStringLiteral("深索引未就绪");
    if (includeVolumes && m_mapView) {
        if (m_lastPublished.isValid())
            lines << QStringLiteral("最近成功更新 %1").arg(m_lastPublished.toString("yyyy-MM-dd HH:mm:ss"));
        for (qsizetype i = 0; i < m_base.size(); ++i) {
            const auto& volume = m_base[i];
            const auto method = m_methods.value(i, volume.journalId
                ? QStringLiteral("NTFS 快照") : QStringLiteral("快照来源待确认"));
            lines << QStringLiteral("%1  %2  %3 条").arg(volume.root, method).arg(volume.count);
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
        mapSnapshot(path);
        *error = QStringLiteral("无法清除快照：%1").arg(snapshot.errorString());
        return false;
    }
    resetDelta();
    m_methods.clear();
    m_lastPublished = {};
    m_indexError.clear();
    QFile oldState(Utils::dataDir() + "/usnstate.dat");
    if (oldState.exists() && !oldState.remove()) {
        *error = QStringLiteral("无法清除旧游标：%1").arg(oldState.errorString());
        return false;
    }
    return true;
}

void FileIndexer::reindexAsync(bool forceDeep)
{
    if (!m_running.testAndSetRelaxed(0, 1)) {
        m_pendingForce |= forceDeep;
        return;
    }
    if (m_refreshTimer)
        m_refreshTimer->stop();
    emit indexingStarted();

    auto future = QtConcurrent::run([this, forceDeep]() -> int {
        QElapsedTimer timer;
        timer.start();

        QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
        const bool deepEnabled = cfg.value("index/deep", true).toBool();

        bool haveCache = false;
        {
            QWriteLocker lock(&m_lock);
            m_deepEnabled = deepEnabled;
            if (deepEnabled) {
                haveCache = m_mapView || mapSnapshot(Utils::dataDir() + "/deepindex.dat");
            } else {
                unmapSnapshot();
                resetDelta();
                m_methods.clear();
                m_lastPublished = {};
                m_indexError.clear();
            }
        }

        const auto exclusions = exclusionNames(cfg);
        const int deepLimit = qBound(100000, cfg.value("index/maxEntries", 5000000).toInt(), 20000000);
        startWatchers(quickRoots(), exclusions);

        // 4) 深索引更新：USN 增量优先（管理员 + 有状态），否则全量重建
        if (deepEnabled) {
            const DeepStatus st = (haveCache && !forceDeep)
                ? incrementalDeep(deepLimit, exclusions) : DeepStatus::NeedRebuild;
            if (st == DeepStatus::Ok) {
                {
                    QWriteLocker lock(&m_lock);
                    m_indexError.clear();
                    m_lastPublished = QDateTime::currentDateTime();
                }
                Utils::log(QString("deep index incremental ok in %1ms (quick=%2 deep=%3)")
                               .arg(timer.elapsed()).arg(count()).arg(deepCount()));
            } else if (st == DeepStatus::NoAccess && !forceDeep && !cacheTooOld()) {
                recordError(QStringLiteral("本次未取得卷访问权限"));
                Utils::log(QString("deep index: no admin rights, keep snapshot "
                                   "(quick=%1 deep=%2)").arg(count()).arg(deepCount()));
            } else {
                QElapsedTimer t2;
                t2.start();
                if (rebuildDeepAll(deepLimit, exclusions))
                    Utils::log(QString("deep index full rebuild in %1s (quick=%2 deep=%3)")
                                   .arg(t2.elapsed() / 1000).arg(count()).arg(deepCount()));
            }
        }

        int total = 0;
        {
            QReadLocker lock(&m_lock);
            total = m_entries.size();
            for (const MappedVol& v : m_base)
                total += int(v.count);
            total += m_add.size();
            total -= qMin<qint64>(m_removed.size(), total > 0 ? total : 0);
        }
        return total;
    });

    auto* watcher = new QFutureWatcher<int>(this);
    connect(watcher, &QFutureWatcher<int>::finished, this, [this, watcher] {
        QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
        const int hours = qBound(0, cfg.value("index/refreshHours", 6).toInt(), 168);
        if (hours > 0) {
            if (!m_refreshTimer) {
                m_refreshTimer = new QTimer(this);
                m_refreshTimer->setSingleShot(true);
                connect(m_refreshTimer, &QTimer::timeout, this, [this] { reindexAsync(); });
            }
            m_refreshTimer->start(hours * 3600 * 1000);
        }
        m_running.storeRelaxed(0);
        emit indexingFinished(watcher->result());
        watcher->deleteLater();
        if (std::exchange(m_pendingForce, false))
            reindexAsync(true);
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
    m_mapSize = 0;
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
        if (p + 4 > end) return false;
        memcpy(out, p, 4); p += 4; return true;
    };
    auto readU64 = [&](quint64* out) {
        if (p + 8 > end) return false;
        memcpy(out, p, 8); p += 8; return true;
    };

    QVector<MappedVol> base;
    quint32 volCount = 0;
    bool ok = memcmp(p, "LTDI2", 5) == 0;
    if (ok) {
        p += 5;
        ok = readU32(&volCount) && volCount <= 64;
    }
    if (ok) {
        for (quint32 vi = 0; vi < volCount && ok; ++vi) {
            quint32 rootLen = 0;
            if (!readU32(&rootLen) || rootLen == 0 || rootLen > end - p) { ok = false; break; }
            MappedVol v;
            v.root = QString::fromUtf8(p, int(rootLen));
            p += rootLen;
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
    m_mapSize = sz.QuadPart;
    m_base = base;
    m_lastPublished = QFileInfo(path).lastModified();
    return true;
}


// ---------- 深索引：全量重建 ----------

void FileIndexer::resetDelta()
{
    m_vols.clear();
    m_add.clear();
    m_addArena.clear();
    m_removed.clear();
}

void FileIndexer::recordError(const QString& error)
{
    QWriteLocker lock(&m_lock);
    m_indexError = error;
    Utils::log(QStringLiteral("文件索引刷新失败 · %1").arg(error));
}

bool FileIndexer::publishSnapshot(QSaveFile& file, const QString& path, const QStringList& methods)
{
    QWriteLocker lock(&m_lock);
    const bool hadSnapshot = m_mapView != nullptr;
    const auto lastPublished = m_lastPublished;
    unmapSnapshot();
    if (!file.commit()) {
        if (hadSnapshot && mapSnapshot(path))
            m_lastPublished = lastPublished;
        else
            resetDelta();
        m_indexError = QStringLiteral("快照替换失败：%1").arg(file.errorString());
    } else {
        resetDelta();
        m_methods.clear();
        m_lastPublished = {};
        if (mapSnapshot(path)) {
            m_methods = methods;
            m_indexError.clear();
            for (qsizetype i = 0; i < m_base.size(); ++i)
                Utils::log(QStringLiteral("文件索引发布 · %1 · %2 · %3 条")
                               .arg(m_base[i].root, m_methods.value(i)).arg(m_base[i].count));
            return true;
        }
        m_indexError = QStringLiteral("新快照已保存，挂载失败");
    }
    Utils::log(QStringLiteral("文件索引刷新失败 · %1").arg(m_indexError));
    return false;
}

bool FileIndexer::rebuildDeepAll(int limit, const QSet<QString>& exclusions)
{
    const QStringList roots = fixedDriveRoots();

    // 构建临时卷数据（MFT 优先，失败回退目录遍历）
    struct FreshVol {
        QString root;
        QVector<FileDeepEntry> entries;
        QByteArray arena;
        quint64 journalId = 0, nextUsn = 0;
    };
    QStringList methods;
    QVector<FreshVol> fresh;
    fresh.reserve(roots.size());

    for (const QString& root : roots) {
        FreshVol v;
        v.root = root;

        UsnIndex::VolumeHandle vol;
        UsnIndex::EnumResult er;
        bool mftOk = false;
        if (vol.open(root)) {
            mftOk = UsnIndex::enumVolumeMft(vol.vol, er);
            if (!mftOk)
                Utils::log(QString("MFT enum failed for %1 err=%2").arg(root).arg(GetLastError()));
            vol.close();
        } else {
            Utils::log(QString("volume open failed for %1 err=%2 (回退目录遍历)")
                           .arg(root).arg(GetLastError()));
        }

        if (mftOk) {
            // 由 FRN 父链组合完整路径（memoized）
            struct PathInfo { int off = -1; int len = 0; int nameLen8 = 0; bool emitFlag = false; bool done = false; };
            const int n = er.frn.size();
            QVector<PathInfo> info(n);
            QHash<quint64, int> byFrn;
            byFrn.reserve(n * 2);
            for (int i = 0; i < n; ++i)
                byFrn.insert(er.frn[i], i);

            std::function<void(int)> compose = [&](int i) {
                if (info[i].done)
                    return;
                info[i].done = true;
                const QString name = QString::fromUtf16(
                    reinterpret_cast<const char16_t*>(er.names.constData() + er.nameOff[i]),
                    int(er.nameLen[i]) / 2);
                QString parentPath;
                bool parentEmit = true;
                if (er.frn[i] == 5) { // 卷根
                    parentPath = v.root;
                    parentEmit = false;
                } else if (er.parent[i] == 5) {
                    parentPath = v.root;
                } else {
                    const int p = byFrn.value(er.parent[i], -1);
                    if (p >= 0 && p != i) {
                        compose(p);
                        parentPath = QString::fromUtf8(v.arena.constData() + info[p].off, info[p].len);
                        parentEmit = info[p].emitFlag;
                    } else {
                        parentPath = v.root; // 孤儿记录挂根
                    }
                }
                const QString full = parentPath.endsWith('/')
                    ? parentPath + name : parentPath + "/" + name;
                const QByteArray utf8 = full.toUtf8();
                info[i].off = v.arena.size();
                v.arena.append(utf8);
                info[i].len = utf8.size();
                info[i].nameLen8 = int(name.toUtf8().size());
                info[i].emitFlag = parentEmit && er.frn[i] != 5 && name != "."
                                   && !name.startsWith('$') && !exclusions.contains(name.toCaseFolded())
                                    && !(er.attrs[i] & kExcludedAttributes);
            };

            bool capped = false;
            for (int i = 0; i < n; ++i) {
                compose(i);
                if (!info[i].emitFlag)
                    continue;
                if (v.entries.size() == limit) {
                    capped = true;
                    break;
                }
                FileDeepEntry e;
                e.offset = quint32(info[i].off);
                e.len = quint32(info[i].len);
                e.nameStart = e.len - quint32(info[i].nameLen8);
                e.isDir = (er.attrs[i] & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0;
                e.frn = er.frn[i];
                v.entries.append(e);
            }
            methods << (capped ? QStringLiteral("NTFS 枚举 · 已达条目上限") : QStringLiteral("NTFS 枚举"));
            if (!capped) {
                v.journalId = er.journal.journalId;
                v.nextUsn = er.journal.nextUsn;
            }
        } else {
            // 无管理员权限 / 非 NTFS：目录遍历回退
            Coverage coverage;
            walkTree(root, kDirectoryDepth, exclusions, coverage, [&](const QString& name, const QString& path, bool isDir) {
                const QByteArray utf8 = path.toUtf8();
                if (v.entries.size() == limit || quint64(v.arena.size()) + quint64(utf8.size()) > UINT32_MAX)
                    return false;
                const quint32 offset = quint32(v.arena.size());
                v.arena += utf8;
                v.entries.append({offset, quint32(utf8.size()), quint32(utf8.size() - name.toUtf8().size()),
                                  quint8(isDir), 0});
                return true;
            });
            QString method = QStringLiteral("目录遍历");
            if (coverage.unreadable)
                method += QStringLiteral(" · %1 处未能完整读取").arg(coverage.unreadable);
            if (coverage.limit)
                method += QStringLiteral(" · 已达条目上限");
            if (coverage.depthLimited)
                method += QStringLiteral(" · 已达遍历深度");
            methods << method;
        }
        v.arena.squeeze();
        v.entries.squeeze();
        fresh.append(v);
    }

    // 写文件（同一 LTDI2 布局），随后映射文件并释放内存副本
    if (fresh.size() > 64 || std::any_of(fresh.cbegin(), fresh.cend(), [](const FreshVol& volume) {
            return volume.entries.size() > 20000000 || quint64(volume.arena.size()) > UINT32_MAX;
        })) {
        recordError(QStringLiteral("扫描结果超出快照格式上限"));
        return false;
    }
    const QString path = Utils::dataDir() + "/deepindex.dat";
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        recordError(QStringLiteral("无法打开快照临时文件：%1").arg(f.errorString()));
        return false;
    }
    QByteArray out;
    out.append("LTDI2", 5);
    const auto put32 = [&out](quint32 x) { char b[4]; memcpy(b, &x, 4); out.append(b, 4); };
    const auto put64 = [&out](quint64 x) { char b[8]; memcpy(b, &x, 8); out.append(b, 8); };
    put32(quint32(fresh.size()));
    for (const FreshVol& v : fresh) {
        const QByteArray rootUtf8 = v.root.toUtf8();
        put32(quint32(rootUtf8.size()));
        out.append(rootUtf8);
        put64(v.journalId);
        put64(v.nextUsn);
        put32(quint32(v.entries.size()));
        put32(quint32(v.arena.size()));
        QByteArray block;
        block.reserve(v.entries.size() * kPackedEntrySize);
        for (const FileDeepEntry& e : v.entries) {
            char b[kPackedEntrySize];
            memcpy(b, &e.offset, 4);
            memcpy(b + 4, &e.len, 4);
            memcpy(b + 8, &e.nameStart, 4);
            b[12] = e.isDir;
            memcpy(b + 13, &e.frn, 8);
            block.append(b, kPackedEntrySize);
        }
        out.append(block);
        out.append(v.arena);
    }
    if (f.write(out) != out.size() || !f.flush()) {
        recordError(QStringLiteral("快照写入失败：%1").arg(f.errorString()));
        return false;
    }
    return publishSnapshot(f, path, methods);
}

// ---------- 深索引：USN 增量 ----------

// 用 OpenFileById 拿一个文件引用号对应的完整路径（用于组合新增文件的路径）
QString parentPathById(HANDLE vol, quint64 parentFrn)
{
    FILE_ID_DESCRIPTOR fid;
    fid.dwSize = sizeof(fid);
    fid.Type = FileIdType;
    fid.FileId.QuadPart = LONGLONG(parentFrn);
    HANDLE ph = OpenFileById(vol, &fid, GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, 0);
    if (ph == INVALID_HANDLE_VALUE || !ph)
        return {};
    WCHAR buf[4096];
    const DWORD n = GetFinalPathNameByHandleW(ph, buf, 4096, FILE_NAME_NORMALIZED);
    CloseHandle(ph);
    if (n == 0)
        return {};
    QString path = QString::fromWCharArray(buf, int(n));
    path.remove("\\\\?\\");
    return QDir::fromNativeSeparators(path);
}

FileIndexer::DeepStatus FileIndexer::incrementalDeep(int limit, const QSet<QString>& exclusions)
{
    QWriteLocker lock(&m_lock);
    if (m_base.isEmpty())
        return DeepStatus::NeedRebuild;
    DeepStatus status = DeepStatus::Ok;
    int changed = 0;

    for (const MappedVol& mv : m_base) {
        // 找游标
        VolRuntime* cur = nullptr;
        for (VolRuntime& v : m_vols)
            if (v.root.compare(mv.root, Qt::CaseInsensitive) == 0)
                cur = &v;
        if (!cur) {
            m_vols.append({mv.root, mv.journalId, mv.nextUsn});
            cur = &m_vols.last();
        }
        if (cur->journalId == 0 || cur->nextUsn == 0 || mv.count == 0 || mv.count >= quint32(limit)) {
            status = DeepStatus::NeedRebuild;
            continue;
        }
        UsnIndex::VolumeHandle vol;
        if (!vol.open(mv.root)) {
            Utils::log(QString("usn incremental skip %1: open failed err=%2 (需要管理员权限)")
                           .arg(mv.root).arg(GetLastError()));
            status = DeepStatus::NoAccess;
            continue;
        }
        const UsnIndex::JournalInfo j = UsnIndex::queryJournal(vol.vol);
        if (!j.ok || j.journalId != cur->journalId) {
            Utils::log(QString("usn incremental skip %1: journal mismatch").arg(mv.root));
            status = DeepStatus::NeedRebuild;
            continue;
        }
        QVector<UsnIndex::RawChange> changes;
        if (!UsnIndex::readChanges(vol.vol, cur->journalId, cur->nextUsn, j.nextUsn, changes)) {
            status = DeepStatus::NeedRebuild;
            continue;
        }
        if (changes.isEmpty()) {
            cur->nextUsn = j.nextUsn;
            continue;
        }

        const HANDLE volHandle = vol.vol;
        for (const UsnIndex::RawChange& c : changes) {
            const bool isDir = (c.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (c.reason & (USN_REASON_FILE_CREATE | USN_REASON_RENAME_NEW_NAME)) {
                if (isDir && (c.reason & USN_REASON_RENAME_NEW_NAME))
                    return DeepStatus::NeedRebuild; // 目录改名 → 整棵子树路径失效
                if (exclusions.contains(c.name.toCaseFolded()) || c.name.startsWith('$') || c.name == "."
                    || (c.attrs & kExcludedAttributes))
                    continue;
                // 父目录路径：优先用 OpenFileById（不依赖任何内存索引）
                QString parentPath;
                if (c.parentFrn == 5) {
                    parentPath = mv.root;
                } else {
                    parentPath = parentPathById(volHandle, c.parentFrn);
                    if (parentPath.isEmpty()) {
                        // 父目录已不在（瞬间删除等）
                        continue;
                    }
                }
                if (!pathIndexable(parentPath, exclusions))
                    continue;
                const QString full = parentPath.endsWith('/')
                    ? parentPath + c.name : parentPath + "/" + c.name;
                FileDeepEntry e;
                const QByteArray u8 = full.toUtf8();
                e.offset = quint32(m_addArena.size());
                m_addArena.append(u8);
                e.len = quint32(m_addArena.size() - e.offset);
                e.nameStart = e.len - quint32(c.name.toUtf8().size());
                e.isDir = isDir ? 1 : 0;
                e.frn = c.frn;
                m_add.append(e);
                ++changed;
            }
            if (c.reason & (USN_REASON_FILE_DELETE | USN_REASON_RENAME_OLD_NAME)) {
                // 删除 = 墓碑（基础快照按 frn 跳过）；增量新增的条目直接移除
                for (int i = m_add.size() - 1; i >= 0; --i) {
                    if (m_add[i].frn == c.frn) {
                        m_add.removeAt(i);
                        break;
                    }
                }
                m_removed.insert(c.frn);
                ++changed;
            }
        }
        cur->nextUsn = j.nextUsn;
        Q_UNUSED(changed);
    }
    if (m_add.size() + m_removed.size() > 30000) {
        Utils::log("delta too large, triggering full rebuild");
        return DeepStatus::NeedRebuild;
    }
    return status;
}

bool FileIndexer::cacheTooOld() const
{
    QFileInfo f(Utils::dataDir() + "/deepindex.dat");
    if (!f.exists())
        return true;
    QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    const int hours = cfg.value("index/refreshHours", 6).toInt();
    if (hours <= 0)
        return false;
    return f.lastModified().msecsTo(QDateTime::currentDateTime()) > qint64(hours) * 3600 * 1000;
}

void FileIndexer::removeDeltaByFrn(quint64 frn)
{
    for (int i = m_add.size() - 1; i >= 0; --i) {
        if (m_add[i].frn == frn) {
            m_add.removeAt(i);
            return;
        }
    }
}

void FileIndexer::applyUsnDelete(quint64 frn)
{
    m_removed.insert(frn);
    removeDeltaByFrn(frn);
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
    QVector<FileEntry> res, dirs;
    const FileQuery q(query.trimmed());
    if (!q.valid || limit <= 0)
        return {};
    const int cap = 2 * (limit + 1);

    QReadLocker lock(&m_lock);

    // ---- 快索引（source 0）：本来就是 QString，不物化新东西 ----
    QVector<const FileEntry*> qb[kFileBucketCount];
    for (const FileEntry& e : m_entries) {
        const int bucket = fileBucket(e.name, e.path, q, e.isDir);
        if (bucket >= 0)
            pushQuick(qb[bucket], e, cap);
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
                for (quint32 i = sg.from; i < sg.to; ++i) {
                    PackedDeepEntry de;
                    memcpy(&de, entries + qint64(i) * kPackedEntrySize, kPackedEntrySize);
                    if (m_removed.contains(de.frn))
                        continue;
                    if (de.nameStart >= de.len || quint64(de.offset) + de.len > v.arenaLen)
                        continue;
                    const int nameLen = int(de.len) - int(de.nameStart);
                    const char* path = arena + de.offset;
                    const char* nameStart = path + de.nameStart;
                    if (!mayMatch(q.probePath ? path : nameStart, q.probePath ? int(de.len) : nameLen, q))
                        continue;
                    DeepCand c;
                    c.path = path;
                    c.len = int(de.len);
                    c.nameStart = int(de.nameStart);
                    c.isDir = de.isDir != 0;
                    bool astral = false;
                    utf16LenOf(c.path, c.len, &astral);
                    c.astral = astral;
                    const QString name = QString::fromUtf8(nameStart, nameLen);
                    c.nameSize = name.size();
                    const int bucket = fileBucket(name, q.paths.isEmpty() ? QString() : QString::fromUtf8(path, de.len),
                                                  q, c.isDir);
                    if (bucket >= 0)
                        pushBounded(me[bucket], c, cap);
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

    // 增量新增那批（几千条量级，留在本线程扫）
    const char* addArena = m_addArena.constData();
    for (const FileDeepEntry& de : m_add) {
        if (de.nameStart >= de.len || quint64(de.offset) + de.len > quint64(m_addArena.size()))
            continue;
        const char* nameStart = addArena + de.offset + de.nameStart;
        const int nameLen = int(de.len) - int(de.nameStart);
        const char* path = addArena + de.offset;
        if (!mayMatch(q.probePath ? path : nameStart, q.probePath ? int(de.len) : nameLen, q))
            continue;
        DeepCand c;
        c.path = addArena + de.offset;
        c.len = int(de.len);
        c.nameStart = int(de.nameStart);
        c.isDir = de.isDir != 0;
        bool astral = false;
        utf16LenOf(c.path, c.len, &astral);
        c.astral = astral;
        const QString name = QString::fromUtf8(nameStart, nameLen);
        c.nameSize = name.size();
        const int bucket = fileBucket(name, q.paths.isEmpty() ? QString() : QString::fromUtf8(path, de.len),
                                      q, c.isDir);
        if (bucket >= 0)
            pushBounded(db[bucket], c, cap);
    }

    // ---- 按 (名称相关度, 文件类型, 来源, 名字长度, 路径) 发出去，边发边按路径去重 ----
    QSet<QString> seen;
    const auto emitHit = [&](FileEntry entry) {
        auto& out = entry.isDir ? dirs : res;
        if (out.size() <= limit)
            out.append(std::move(entry));
    };
    for (int score = 0; score < kFileBucketCount; ++score) {
        // 同一相关度和类型优先显示快索引结果。
        for (int source = 0; source < 2; ++source) {
            if (source == 0) {
                for (const FileEntry* e : qb[score]) {
                    const QString key = QDir::fromNativeSeparators(e->path).toCaseFolded();
                    if (seen.contains(key))
                        continue;
                    seen.insert(key);
                    emitHit(*e);
                }
            } else {
                for (const DeepCand& c : db[score]) {
                    const QString path = QString::fromUtf8(c.path, c.len);
                    const QString key = QDir::fromNativeSeparators(path).toCaseFolded();
                    if (seen.contains(key))
                        continue;
                    seen.insert(key);
                    emitHit({QString::fromUtf8(c.path + c.nameStart, c.len - c.nameStart), path, c.isDir});
                }
            }
        }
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
    FileDeepEntry delta;
    delta.len = utf8.size();
    delta.nameStart = delta.len - name.toUtf8().size();
    delta.frn = 1;
    fixture.m_addArena = utf8;
    fixture.m_add.append(delta);
    const auto incremental = fixture.search(QStringLiteral("创作灵感"), 8);
    bool ok = incremental.size() == 1 && incremental[0].name == name && incremental[0].path == path;
    PackedDeepEntry packed{};
    packed.len = delta.len;
    packed.nameStart = delta.nameStart;
    packed.frn = 1;
    QByteArray snapshot(reinterpret_cast<const char*>(&packed), kPackedEntrySize);
    snapshot.append(utf8);
    fixture.m_add.clear();
    fixture.m_mapView = snapshot.data();
    MappedVol volume;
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
    const auto addFile = [&fixture](const QString& path) {
        const auto raw = path.toUtf8();
        const auto suffix = raw.lastIndexOf('/') + 1;
        const auto offset = quint32(fixture.m_addArena.size());
        fixture.m_addArena += raw;
        fixture.m_add.append({offset, quint32(raw.size()), quint32(suffix), 0, offset + 100});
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
            && fixture.publishSnapshot(file, path, {QStringLiteral("目录遍历")});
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
    fixture.m_removed.insert(1);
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
    if (!replaced || !consistent || !fixture.m_removed.isEmpty()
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
