#pragma once

#include <QVector>
#include <QStringList>

#include "AppScanner.h"

// Windows 内置面板和工具，包括虚拟文件夹、控制面板、MSC、系统 exe 和设置页。
// 系统入口与别名仅用于宿主的内存索引，不写入 apps.json。
namespace SysTools {

struct Entry : AppEntry {
    QStringList aliases;
    QString systemId;
    QString description;
};

QVector<Entry> systemTools();
QVector<Entry> mergeApps(const QVector<AppEntry>& scanned);
Entry systemEntry(const QString& id);
bool isSettingsTarget(const QString& target);
bool isActionAvailable(const Entry& entry);
Entry launchCommand(Entry entry);
bool launchAction(const Entry& entry, bool admin = false);
bool aliasMatches(const Entry& app, const QString& query);

// 电源那两件事：搜索框里整条输入「休眠 / sleep」「关机 / shutdown」时回车直接动手。
// 返回空串 = 已经叫起来了；非空 = 人话原因（没开休眠、权限不够…）—— 调用方必须照说，
// 不许把失败咽下去（"按了没反应"是这程序里最难查的形状）。
QString hibernateNow();
QString shutDownNow();
// 这台机器现在**能不能**休眠（固件支持且系统里已启用）。搜索框拿它决定那一行怎么说：
// 没开就别等人按下才报错，把「powercfg /h on」直接写在说明里
// （2026-10-19 这台机器实测：`powercfg /a` 报「休眠：尚未启用休眠」）。
bool hibernationEnabled();

} // namespace SysTools
