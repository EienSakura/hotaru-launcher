#pragma once
#include "core-api.h"

#include <QAtomicInt>
#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QReadWriteLock>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

class QSaveFile;
class QTimer;

// 快索引：常用目录（限定深度）+ 实时监听，新鲜度优先
// 深索引：全盘文件名，快照文件 mmap，内存不占私有页
struct FileEntry {
    QString name;
    QString path;
    bool isDir = false;
};

// 深索引的一条：路径整体存在 arena 字节池里，nameStart 起是文件名
struct FileDeepEntry {
    quint32 offset = 0;
    quint32 len = 0;
    quint32 nameStart = 0;
    quint8 isDir = 0;
    quint64 frn = 0;
};

class LTOOL_CORE_API FileIndexer : public QObject {
    Q_OBJECT
public:
    enum class DeepStatus { Ok, NoAccess, NeedRebuild };

    struct QuickRoot {
        QString dir;
        int depth = 0;
        bool explicitRoot = false;
    };

    struct SearchPage {
        QVector<FileEntry> entries;
        bool hasMore = false;
    };

    static FileIndexer& instance();

    int count() const;
    int deepCount() const;
    QVector<QuickRoot> quickRoots();

    // forceDeep=true 跳过增量，直接重扫全盘快照
    void reindexAsync(bool forceDeep = false);
    bool restoreCachedSnapshot();
    bool clearCache(QString* error);
    QString indexStatus(bool includeVolumes = false) const;
    bool isIndexing() const { return m_running.loadRelaxed() != 0; }
    QVector<FileEntry> search(const QString& query, int limit) const;
    QVector<FileEntry> search(const QString& query, int limit, int reserveFolders) const;
    SearchPage searchPage(const QString& query, int limit, int reserveFolders = 0) const;
    static bool searchSelftest();
    static bool snapshotSelftest();
    static bool directorySelftest();

signals:
    void indexingStarted();
    void indexingFinished(int total);
    void directoryStatusChanged();

private:
    FileIndexer() = default;
    ~FileIndexer() override;
    Q_DISABLE_COPY(FileIndexer)

    // 快照文件里的一个卷：数据留在映射视图内，只记偏移
    struct MappedVol {
        QString root;
        quint64 journalId = 0;
        quint64 nextUsn = 0;
        quint64 entryOff = 0;
        quint64 arenaOff = 0;
        quint32 count = 0;
        quint32 arenaLen = 0;
    };

    // 增量游标（usnstate.dat）
    struct VolRuntime {
        QString root;
        quint64 journalId = 0;
        quint64 nextUsn = 0;
    };

    bool mapSnapshot(const QString& path);
    void unmapSnapshot();
    void resetDelta();
    bool publishSnapshot(QSaveFile& file, const QString& path, const QStringList& methods);
    void recordError(const QString& error);
    bool rebuildDeepAll(int limit, const QSet<QString>& exclusions);
    DeepStatus incrementalDeep(int limit, const QSet<QString>& exclusions);
    bool cacheTooOld() const;
    void removeDeltaByFrn(quint64 frn);
    void applyUsnDelete(quint64 frn);

    void startWatchers(const QVector<QuickRoot>& roots, const QSet<QString>& exclusions);
    void stopWatchers();
    void watcherLoop(void* ctx);
    void rebuildQuickSync(const QVector<QuickRoot>& roots, const QSet<QString>& exclusions);
    void watcherApplyAdd(const QString& path, const QuickRoot& root, const QSet<QString>& exclusions);
    void watcherApplyRemove(const QString& path);

    mutable QReadWriteLock m_lock;
    QVector<FileEntry> m_entries;
    QStringList m_directoryStatus;

    QVector<MappedVol> m_base;
    QStringList m_methods;
    QDateTime m_lastPublished;
    QString m_indexError;
    bool m_deepEnabled = true;
    QVector<VolRuntime> m_vols;
    QVector<FileDeepEntry> m_add;
    QByteArray m_addArena;
    QSet<quint64> m_removed;

    // mmap 三件套按 void* 存，头文件不引 windows.h
    void* m_mapFile = nullptr;
    void* m_mapObj = nullptr;
    void* m_mapView = nullptr;
    qint64 m_mapSize = 0;

    void* m_watchCtx = nullptr;
    QTimer* m_refreshTimer = nullptr;
    bool m_pendingForce = false;
    QAtomicInt m_running {0};
};
