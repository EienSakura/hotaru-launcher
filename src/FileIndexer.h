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

class QSaveFile;
class QTimer;

// 快索引：常用目录（限定深度）+ 实时监听，新鲜度优先
// 深索引：全盘文件名，快照文件 mmap，内存不占私有页
struct FileEntry {
    QString name;
    QString path;
    bool isDir = false;
};

class LTOOL_CORE_API FileIndexer : public QObject {
    Q_OBJECT
public:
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
    SearchPage searchPage(const QString& query, int limit, int reserveFolders, const QString& defaultType,
                          bool interpretFilters = true) const;
    struct TypeExpression {
        QString remainder;
        QStringList types;
    };
    static TypeExpression typeExpression(const QString& query);
    static bool searchSelftest();
    static bool snapshotSelftest();
    static bool directorySelftest();
    static bool incrementalSelftest();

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
        QString identity;
        QString method;
        QDateTime updated;
        quint64 journalId = 0;
        quint64 nextUsn = 0;
        quint64 entryOff = 0;
        quint64 arenaOff = 0;
        quint32 count = 0;
        quint32 arenaLen = 0;

        QString key() const { return identity + '|' + root; }
    };

    // 增量只保存在内存。重启从该卷快照的日志位置重放。
    struct VolRuntime {
        quint64 nextUsn = 0;
        QDateTime updated;
        QHash<quint64, FileEntry> added;
        QSet<quint64> removed;
    };

    struct VolumeImage {
        MappedVol volume;
        QByteArray entries;
        QByteArray arena;
    };

    struct SyncResult {
        bool changed = false;
        bool live = false;
        bool more = false;
    };

    bool mapSnapshot(const QString& path);
    void verifyCachedVolumes();
    void unmapSnapshot();
    void resetDelta();
    bool publishSnapshot(QSaveFile& file, const QString& path, const QSet<QString>& retained = {});
    void recordError(const QString& error);
    bool writeSnapshot(const QString& path, const QVector<VolumeImage>& images, const QSet<QString>& retained);
    VolumeImage buildVolume(const QString& root, const QString& identity, int limit,
                            const QSet<QString>& exclusions);
    SyncResult syncVolumes(bool force, bool liveOnly, int limit, const QSet<QString>& exclusions, int hours);
    void refreshAsync(bool forceDeep, bool liveOnly);
    void applyChanges(const QString& key, quint64 next, const QHash<quint64, FileEntry>& changes);
    bool baseContains(const MappedVol& volume, quint64 frn) const;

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
    QDateTime m_lastPublished;
    QString m_indexError;
    QString m_liveError;
    bool m_deepEnabled = true;
    bool m_snapshotNeedsRewrite = false;
    QHash<QString, VolRuntime> m_vols;

    // mmap 三件套按 void* 存，头文件不引 windows.h
    void* m_mapFile = nullptr;
    void* m_mapObj = nullptr;
    void* m_mapView = nullptr;

    void* m_watchCtx = nullptr;
    QTimer* m_refreshTimer = nullptr;
    QTimer* m_liveTimer = nullptr;
    bool m_pendingForce = false;
    QAtomicInt m_running {0};
};
