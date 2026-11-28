#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace FileFilters {

inline constexpr char enabledKey[] = "search/enableFileFilters";

struct Option {
    QString id;
    QString label;
    QString pinyin;
    QStringList extensions;
};

inline const QVector<Option>& options()
{
    static const QVector<Option> values{
        {"all", "全部", {}, {}},
        {"file", "文件", "wj", {}},
        {"dir", "文件夹", "wjj", {}},
        {"pic", "图片", "tp", {"jpg", "jpeg", "png", "gif", "webp", "bmp", "ico", "heic", "svg", "tif", "tiff"}},
        {"video", "视频", "sp", {"mp4", "mkv", "mov", "avi", "wmv", "webm", "m4v"}},
        {"audio", "音频", "yp", {"mp3", "flac", "wav", "aac", "m4a", "ogg", "wma", "ape", "opus"}},
        {"zip", "压缩包", "ysb", {"zip", "7z", "rar", "tar", "gz", "bz2", "xz", "tgz", "tar.gz", "tar.bz2", "tar.xz"}},
        {"exe", "执行文件", "zxwj", {"exe", "com", "bat", "cmd", "msi", "msp", "scr"}}
    };
    return values;
}

inline const Option* find(const QString& text)
{
    if (text.isEmpty())
        return nullptr;
    for (const auto& option : options())
        if (text.compare(option.id, Qt::CaseInsensitive) == 0 || text == option.label
            || text.compare(option.pinyin, Qt::CaseInsensitive) == 0)
            return &option;
    return nullptr;
}

} // namespace FileFilters
