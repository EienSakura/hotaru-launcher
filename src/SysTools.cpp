#include "SysTools.h"

#include "Utils.h"
#include "platform/Launch.h"

#include <QProcess>
#include <QDir>
#include <QFileInfo>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#include <powrprof.h>   // CallNtPowerInformation(SystemPowerCapabilities) —— 休眠开没开
#endif

namespace {

#ifdef _WIN32
constexpr QLatin1StringView recycleBinTarget("shell:RecycleBinFolder");
#endif

// 一条系统面板/工具：target 直接交给 ShellExecute，所以 .cpl/.msc/ms-settings:/裸 exe 都行。
// 名字必须是中文 —— 搜索框那侧靠拼音匹配（"renwuguanliqi"/"rwglq" 要能命中"任务管理器"）。
//
// ⚠️ 这份清单是 2026-10-12 重建的：原文件在事故里丢了，名字和条目按 Windows 上
// 本来就有的那些面板重列了一遍，和你以前手调过的那份**不一定一模一样**，请过一眼删减。
SysTools::Entry tool(const QString& name, const QString& target, const QStringList& aliases = {})
{
    SysTools::Entry e;
    e.name = name;
    e.target = target;
    const QString suffix = QFileInfo(target).suffix();
    if (suffix == QLatin1String("msc") || suffix == QLatin1String("cpl")
        || target == QLatin1String("drivers/etc/hosts"))
        e.systemId = QFileInfo(target).fileName();
#ifdef _WIN32
    if (!target.startsWith(QStringLiteral("ms-settings:"))) {
        static const QString system = [] {
            wchar_t path[MAX_PATH];
            const UINT size = GetSystemDirectoryW(path, MAX_PATH);
            return size && size < MAX_PATH ? QString::fromWCharArray(path, size) : QString();
        }();
        e.target = system.isEmpty() ? QString() : QDir::cleanPath(QDir(system).filePath(target));
        if (!QFileInfo::exists(e.target))
            e.target.clear();
    }
#endif
    e.aliases = aliases;
    e.category = "system";
    return e;
}

} // namespace

namespace SysTools {

static QVector<Entry> catalog()
{
    QVector<Entry> v;
    // 设置页（ms-settings: 是 Windows 10/11 自带的设置应用）
    v << tool(QStringLiteral("设置"), QStringLiteral("ms-settings:"))
      << tool(QStringLiteral("系统信息"), QStringLiteral("ms-settings:about"))
      << tool(QStringLiteral("显示设置"), QStringLiteral("ms-settings:display"))
      << tool(QStringLiteral("声音设置"), QStringLiteral("ms-settings:sound"))
      << tool(QStringLiteral("通知设置"), QStringLiteral("ms-settings:notifications"))
      << tool(QStringLiteral("应用和功能"), QStringLiteral("ms-settings:appsfeatures"))
      << tool(QStringLiteral("默认应用"), QStringLiteral("ms-settings:defaultapps"))
      << tool(QStringLiteral("启动项设置"), QStringLiteral("ms-settings:startupapps"))
      << tool(QStringLiteral("磁盘清理设置"), QStringLiteral("ms-settings:storagesense"))
      << tool(QStringLiteral("网络设置"), QStringLiteral("ms-settings:network"))
      << tool(QStringLiteral("Windows 更新"), QStringLiteral("ms-settings:windowsupdate"))
      << tool(QStringLiteral("隐私设置"), QStringLiteral("ms-settings:privacy"))
      << tool(QStringLiteral("日期和时间"), QStringLiteral("ms-settings:dateandtime"))
      << tool(QStringLiteral("可选功能"), QStringLiteral("ms-settings:optionalfeatures"), {"optional features"})
      << tool(QStringLiteral("Windows 安全中心"), QStringLiteral("ms-settings:windowsdefender"), {"defender", "防护中心"})
      << tool(QStringLiteral("系统代理"), QStringLiteral("ms-settings:network-proxy"), {"windows 代理", "proxy"})
      << tool(QStringLiteral("蓝牙"), QStringLiteral("ms-settings:bluetooth"), {"bluetooth"})
      << tool(QStringLiteral("打印机和扫描仪"), QStringLiteral("ms-settings:printers"), {"扫描仪", "printers"})
      << tool(QStringLiteral("系统剪贴板设置"), QStringLiteral("ms-settings:clipboard"), {"系统剪贴板", "剪贴板设置"});

    // 传统控制面板小程序
    v << tool(QStringLiteral("控制面板"), QStringLiteral("control.exe"))
      << tool(QStringLiteral("程序和功能"), QStringLiteral("appwiz.cpl"))
      << tool(QStringLiteral("系统属性"), QStringLiteral("sysdm.cpl"))
      << tool(QStringLiteral("显示设置"), QStringLiteral("desk.cpl"))
      << tool(QStringLiteral("电源选项"), QStringLiteral("powercfg.cpl"))
      << tool(QStringLiteral("网络连接"), QStringLiteral("ncpa.cpl"))
      << tool(QStringLiteral("鼠标设置"), QStringLiteral("main.cpl"))
      << tool(QStringLiteral("用户账户"), QStringLiteral("nusrmgr.cpl"));

    // 管理单元与系统 exe（这些要多数一次管理员提权，ShellExecute 会照常弹 UAC）
    v << tool(QStringLiteral("计算器"), QStringLiteral("calc.exe"))
      << tool(QStringLiteral("命令提示符"), QStringLiteral("cmd.exe"))
      << tool(QStringLiteral("Windows PowerShell"), QStringLiteral("WindowsPowerShell/v1.0/powershell.exe"))
      << tool(QStringLiteral("记事本"), QStringLiteral("notepad.exe"))
      << tool(QStringLiteral("任务管理器"), QStringLiteral("taskmgr.exe"))
      << tool(QStringLiteral("服务"), QStringLiteral("services.msc"))
      << tool(QStringLiteral("设备管理器"), QStringLiteral("devmgmt.msc"))
      << tool(QStringLiteral("注册表编辑器"), QStringLiteral("regedit.exe"))
      << tool(QStringLiteral("事件查看器"), QStringLiteral("eventvwr.msc"))
      << tool(QStringLiteral("本地安全策略"), QStringLiteral("secpol.msc"))
      << tool(QStringLiteral("任务计划程序"), QStringLiteral("taskschd.msc"))
      << tool(QStringLiteral("磁盘管理"), QStringLiteral("diskmgmt.msc"))
      << tool(QStringLiteral("组件服务"), QStringLiteral("comexp.msc"))
      << tool(QStringLiteral("系统配置"), QStringLiteral("msconfig.exe"))
      << tool(QStringLiteral("系统信息"), QStringLiteral("msinfo32.exe"))
      << tool(QStringLiteral("本地用户和组"), QStringLiteral("lusrmgr.msc"))
      << tool(QStringLiteral("防火墙高级安全"), QStringLiteral("wf.msc"))
      << tool(QStringLiteral("磁盘清理"), QStringLiteral("cleanmgr.exe"))
      << tool(QStringLiteral("计算机管理"), QStringLiteral("compmgmt.msc"))
      << tool(QStringLiteral("资源监视器"), QStringLiteral("resmon.exe"))
      << tool(QStringLiteral("文件资源管理器"), QStringLiteral("../explorer.exe"), {"资源管理器"})
      << tool(QStringLiteral("启用或关闭 Windows 功能"), QStringLiteral("optionalfeatures.exe"), {"windows 功能"});

#ifdef _WIN32
    Entry recycleBin;
    recycleBin.name = QStringLiteral("回收站");
    recycleBin.target = recycleBinTarget;
    recycleBin.category = QStringLiteral("system");
    recycleBin.systemId = QStringLiteral("recycle-bin");
    recycleBin.aliases = {QStringLiteral("recycle bin"), QStringLiteral("recyclebin")};
    recycleBin.description = QStringLiteral("在文件资源管理器中打开回收站");
    v << recycleBin;
#endif

    auto hosts = tool(QStringLiteral("Hosts 文件"), QStringLiteral("drivers/etc/hosts"), {"host", "主机映射"});
    if (tool({}, QStringLiteral("notepad.exe")).target.isEmpty())
        hosts.target.clear();
    v << hosts;
    auto environment = tool(QStringLiteral("环境变量"), QStringLiteral("SystemPropertiesAdvanced.exe"), {"env", "path"});
    environment.systemId = QStringLiteral("environment");
    if (environment.target.isEmpty()) {
        environment.target = tool({}, QStringLiteral("sysdm.cpl")).target;
        environment.args = QStringLiteral(",3");
    }
    environment.description = QStringLiteral("系统属性 → 高级 → 环境变量");
    v << environment;
    return v;
}

QVector<Entry> systemTools()
{
    auto v = catalog();
    v.erase(std::remove_if(v.begin(), v.end(), [](const AppEntry& e) { return e.target.isEmpty(); }), v.end());
    return v;
}

QVector<Entry> mergeApps(const QVector<AppEntry>& scanned)
{
    auto tools = systemTools();
    QVector<Entry> apps;
    apps.reserve(scanned.size() + tools.size());
    for (const auto& source : scanned) {
        Entry app{source, {}, {}, {}};
        if (app.target.startsWith(QStringLiteral("shell:AppsFolder\\Microsoft.WindowsTerminal_"), Qt::CaseInsensitive)
            || app.target.startsWith(QStringLiteral("shell:AppsFolder\\Microsoft.WindowsTerminalPreview_"), Qt::CaseInsensitive)) {
            app.aliases << app.name << QStringLiteral("终端") << QStringLiteral("terminal");
            app.name = app.target.contains(QStringLiteral("TerminalPreview_"), Qt::CaseInsensitive)
                ? QStringLiteral("Windows 终端预览版") : QStringLiteral("Windows 终端");
            app.category = QStringLiteral("system");
        }
        apps << app;
    }
    for (auto& tool : tools) {
        const auto key = QDir::fromNativeSeparators(tool.target);
        apps.erase(std::remove_if(apps.begin(), apps.end(), [&](const AppEntry& app) {
            if (QString::compare(QDir::fromNativeSeparators(app.target), key, Qt::CaseInsensitive) != 0
                || app.args.trimmed() != tool.args)
                return false;
            if (!app.name.isEmpty() && !tool.aliases.contains(app.name))
                tool.aliases << app.name;
            if (tool.iconFile.isEmpty())
                tool.iconFile = app.iconFile;
            return true;
        }), apps.end());
        apps << tool;
    }
    return apps;
}

Entry systemEntry(const QString& id)
{
    if (id.isEmpty())
        return {};
    static const auto entries = catalog();
    for (const auto& entry : entries)
        if (entry.systemId == id)
            return entry;
    return {};
}

bool isSettingsTarget(const QString& target)
{
#ifdef _WIN32
    if (target.startsWith(QLatin1String("ms-settings:"), Qt::CaseInsensitive)) {
        static const auto entries = catalog();
        for (const auto& entry : entries)
            if (entry.target.compare(target, Qt::CaseInsensitive) == 0)
                return true;
    }
#endif
    return false;
}

Entry launchCommand(Entry entry)
{
    if (entry.systemId == QLatin1String("hosts")) {
        entry.args = QStringLiteral("\"%1\"").arg(QDir::toNativeSeparators(entry.target));
        entry.target = tool({}, QStringLiteral("notepad.exe")).target;
    }
    return entry;
}

bool launchAction(const Entry& entry, bool admin)
{
    if (!isActionAvailable(entry) || (admin && entry.systemId != QLatin1String("hosts")))
        return false;
    const auto command = launchCommand(entry);
    return admin ? Platform::launchAsAdmin(command.target, command.args)
                 : Platform::launch(command.target, command.args, {}, true);
}

bool isActionAvailable(const Entry& entry)
{
#ifdef _WIN32
    if (entry.systemId == QLatin1String("recycle-bin") && entry.target == recycleBinTarget)
        return true;
#endif
    return QFileInfo::exists(entry.target);
}

bool aliasMatches(const Entry& app, const QString& query)
{
    if (app.category != "system")
        return false;
    if (app.aliases.contains(query, Qt::CaseInsensitive))
        return true;
    const QFileInfo target(app.target);
    const QString name = target.completeBaseName().toLower();
    if (query == app.name.toLower() || query == name || query == target.fileName().toLower())
        return true;
    return (name == "calc" && query == "calculator")
        || (name == "cmd" && (query == "命令行" || query == "command prompt"))
        || (name == "powershell" && query == "系统终端")
        || (name == "notepad" && query == "文本编辑器")
        || (name == "taskmgr" && query == "task manager");
}

namespace {

// 走系统自带的 shutdown.exe，而不是 SetSuspendState/ExitWindowsEx：那条要新链 powrprof、
// 还要自己拼特权，而 shutdown.exe 的报错是给人看的（"休眠功能未启用"这类），直接回给界面。
// QProcess + Platform::runWithoutConsole = 不闪黑窗；拿得到退出码和 stderr，失败就能说实话。
QString runShutdown(const QStringList& args)
{
    QProcess p;
    Platform::runWithoutConsole(&p);
    p.start(QStringLiteral("shutdown"), args);
    if (!p.waitForStarted(3000))
        return QStringLiteral("shutdown.exe 起不来：%1").arg(p.errorString());
    // 成功的话这台机器立刻就没了，等 3 秒只为拿一个"它当场就报错"的回话；超时当作已动手。
    if (!p.waitForFinished(3000))
        return QString();
    if (p.exitCode() == 0)
        return QString();
    const QString err = Utils::ConsoleLines::decode(p.readAllStandardError()).trimmed();
    return QStringLiteral("shutdown %1 没成（退出码 %2）%3")
        .arg(args.join(QLatin1Char(' ')))
        .arg(p.exitCode())
        .arg(err.isEmpty() ? QString() : QStringLiteral("：") + err);
}

} // namespace

QString hibernateNow()
{
    return runShutdown({ QStringLiteral("/h") });
}

QString shutDownNow()
{
    return runShutdown({ QStringLiteral("/s"), QStringLiteral("/t"), QStringLiteral("0") });
}

// 这颗 TU 在"非 Windows 也编得过"那份名单里（LTOOL_CORE_PORTABLE_SRC），所以 Win32 那截必须圈起来。
#ifdef _WIN32
bool hibernationEnabled()
{
    SYSTEM_POWER_CAPABILITIES caps{};
    if (CallNtPowerInformation(SystemPowerCapabilities, nullptr, 0, &caps, sizeof(caps)) != 0)
        return false;              // 问不到就按"不能"说，那一行照样给得出路（回车那次仍会报真原因）
    // 成员名按 SDK 那份（winnt.h 的 SYSTEM_POWER_CAPABILITIES）。**两格都要看**：
    // SystemS4 只是"固件支持 S4"，HiberFilePresent 才是"休眠文件在 = 休眠当前启用"。
    // 只查 SystemS4 会和 `powercfg /a` 打架 —— 这台机器实测 SystemS4=1 而 powercfg 说
    // 「休眠：尚未启用休眠」，第一版就因此写错了一行话（2026-10-19 复测抓出来的）。
    return caps.SystemS4 != 0 && caps.HiberFilePresent != 0;
}
#else
bool hibernationEnabled()
{
    return false;                  // 非 Windows 上没有"休眠"这个可叫的东西（#90 那一档）
}
#endif

} // namespace SysTools
