#include "platform/Autostart.h"
#include "platform/AppsFolder.h"
#include "platform/CtrlTap.h"
#include "platform/ResidentLock.h"
#include "FileIndexer.h"
#include "FileFilters.h"
#include "SearchWindow.h"
#include "LauncherTheme.h"
#include "Theme.h"
#include "SettingsDialog.h"
#include "PluginHost.h"
#include "PluginStore.h"
#include "Utils.h"
#include <QSettings>
#include <QDir>
#include <QKeyEvent>
#include "SysTools.h"
#include "WebShortcuts.h"
#include <QCoreApplication>
#include <QApplication>
#include <QDialog>
#include <QLabel>
#include <QFrame>
#include <QGridLayout>
#include <QTabBar>
#include <QToolButton>
#include <QMessageBox>
#include <QMouseEvent>
#include <QTimer>
#include <QPointer>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryFile>
#include <QLineEdit>
#include <QListWidget>
#include <QProcess>
#include <QPushButton>
#include <QThread>
#include <QThreadPool>
#include <QUuid>
#include <cstdio>
#include <memory>
#include <vector>

int runHotaruStartupSelftest()
{
    int failures = 0;
    const auto check = [&](const char* name, bool ok) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };
    struct Event { unsigned key; bool down; unsigned time; bool injected = false; };
    const auto count = [](std::initializer_list<Event> events) {
        CtrlTap tap;
        int hits = 0;
        for (const auto& e : events)
            hits += tap.event(e.key, e.down, e.injected, e.time);
        return hits;
    };
    const unsigned l = CtrlTap::left, r = CtrlTap::right;
    check("完整双击在第二次抬起触发", count({{l,1,1},{l,0,31},{l,1,101},{l,0,131}}) == 1);
    check("第二次按下不提前触发", count({{l,1,1},{l,0,31},{l,1,101}}) == 0);
    check("连续 Ctrl+C 不触发", count({{l,1,1},{'C',1,10},{'C',0,20},{l,0,31},
        {l,1,101},{'C',1,110},{'C',0,120},{l,0,131}}) == 0);
    check("单按后接 Ctrl+V 不触发", count({{l,1,1},{l,0,31},{l,1,101},{'V',1,110},{'V',0,120},{l,0,131}}) == 0);
    check("长按不触发", count({{l,1,1},{l,0,301},{l,1,401},{l,0,431}}) == 0);
    check("自动重复不计次数", count({{l,1,1},{l,1,11},{l,1,21},{l,0,31}}) == 0);
    check("左右交叠不触发", count({{l,1,1},{r,1,10},{l,0,20},{r,0,31}}) == 0);
    check("不同侧点按不配对", count({{l,1,1},{l,0,31},{r,1,101},{r,0,131}}) == 0);
    check("超时不触发", count({{l,1,1},{l,0,31},{l,1,332},{l,0,351}}) == 0);
    check("注入取消候选", count({{l,1,1},{l,0,31},{l,1,101,true},{l,0,131,true}}) == 0);
    check("300ms 和 250ms 边界", count({{l,1,1},{l,0,251},{l,1,551},{l,0,801}}) == 1);
    check("迁移只操作隔离的模拟注册表", Platform::autostartSelftest());
    check("中文路径快照增量文件名及目录配额", FileIndexer::searchSelftest());
    check("Windows 快照替换、占用回退、重启与挂载失败恢复", FileIndexer::snapshotSelftest());
    check("目录规则、条目上限、整目录移入改名与离线恢复", FileIndexer::directorySelftest());
    check("USN 断档、重建、卷隔离、盘符复用和重启游标", FileIndexer::incrementalSelftest());
    const auto key = QStringLiteral("Hotaru.test.") + QUuid::createUuid().toString(QUuid::Id128);
    std::vector<std::unique_ptr<QProcess>> children;
    for (int i = 0; i < 8; ++i) {
        auto child = std::make_unique<QProcess>();
        child->start(QCoreApplication::applicationFilePath(), {"--hotaru-instance-probe", key});
        children.push_back(std::move(child));
    }
    int owners = 0, existing = 0;
    for (auto& child : children) {
        if (!child->waitForFinished(8000)) { child->kill(); child->waitForFinished(); continue; }
        if (child->exitStatus() != QProcess::NormalExit) continue;
        const auto out = child->readAllStandardOutput().trimmed();
        owners += out == "owner";
        existing += out == "existing";
    }
    check("八进程并发只有一个锁拥有者", owners == 1 && existing == 7);
    return failures ? 1 : 0;
}

int runHotaruSearchSelftest()
{
    int failures = 0;
    const auto check = [&](const char* name, bool ok) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        failures += !ok;
    };
    const auto seedFileResults = [] {
        const QByteArray root("T:/");
        QByteArray entries, paths;
        const auto append = [](QByteArray& into, auto value) {
            into.append(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        for (quint32 i = 0; i < 48; ++i) {
            const QByteArray name = (i < 8 ? "exact-eight-paging-" : "paging-")
                + QByteArray::number(i).rightJustified(2, '0') + ".txt";
            append(entries, quint32(paths.size()));
            append(entries, quint32(root.size() + name.size()));
            append(entries, quint32(root.size()));
            append(entries, quint8(0));
            append(entries, quint64(i + 1));
            paths += root + name;
        }
        QByteArray snapshot("LTDI2");
        append(snapshot, quint32(1));
        append(snapshot, quint32(root.size()));
        snapshot += root;
        append(snapshot, quint64(0));
        append(snapshot, quint64(0));
        append(snapshot, quint32(48));
        append(snapshot, quint32(paths.size()));
        snapshot += entries + paths;
        QFile file(Utils::dataDir() + "/deepindex.dat");
        if (!file.open(QIODevice::WriteOnly) || file.write(snapshot) != snapshot.size())
            return false;
        file.close();
        return FileIndexer::instance().restoreCachedSnapshot();
    };
    check("加载文件分页夹具", seedFileResults());
    const auto tools = SysTools::systemTools();
    AppEntry calculator;
    for (const auto& tool : tools)
        if (SysTools::aliasMatches(tool, QStringLiteral("calc"))) {
            calculator = tool;
            break;
        }
    check("计算器来自实际系统目录", QFileInfo(calculator.target).isAbsolute()
          && QFileInfo::exists(calculator.target));
    AppEntry duplicate = calculator;
    duplicate.name = QStringLiteral("calc");
    duplicate.category = QStringLiteral("startmenu");
    QVector<AppEntry> appFixture{duplicate};
    const auto registered = Platform::packagedApps(false);
    QString packagedTarget;
    Platform::PackagedApp iconFixture;
    for (const auto& entry : registered) {
        if (entry.launchPath.startsWith(QStringLiteral("shell:AppsFolder\\Microsoft.WindowsTerminal_"), Qt::CaseInsensitive))
            appFixture << AppEntry{entry.name, entry.launchPath, {}, {}, {}, QStringLiteral("appsfolder")};
        if (packagedTarget.isEmpty() && PinnedApps::isAppsFolderTarget(entry.launchPath))
            packagedTarget = entry.launchPath;
        if (entry.aumid.startsWith(QLatin1String("OpenAI.Codex_"), Qt::CaseInsensitive)
            || (iconFixture.aumid.isEmpty()
                && entry.aumid.startsWith(QLatin1String("Microsoft.WindowsCalculator_"), Qt::CaseInsensitive)))
            iconFixture = entry;
    }
    const bool hasTerminal = appFixture.size() > 1;
    const AppEntry staleTerminal{QStringLiteral("Terminal"),
        QStringLiteral("shell:AppsFolder\\Microsoft.WindowsTerminal_fixture!App"), {}, {}, {}, QStringLiteral("appsfolder")};
    if (!hasTerminal)
        appFixture << staleTerminal;
    if (!iconFixture.aumid.isEmpty()) {
        appFixture << AppEntry{iconFixture.name, {}, {}, iconFixture.launchPath,
                               Utils::iconsDir() + QStringLiteral("/missing.png"), QStringLiteral("appsfolder")};
    }
    AppScanner::saveIndex(appFixture);

    WebEntry quick;
    quick.name = QStringLiteral("我的计算器快捷搜索");
    quick.keys = {QStringLiteral("calc")};
    quick.url = QStringLiteral("https://example.invalid/calculator");
    check("写入隔离的快捷搜索规则", WebShortcuts::saveWebs({quick}));

    SearchWindow window;
    auto* input = window.findChild<QLineEdit*>(QStringLiteral("input"));
    if (!input)
        return 1;
    const auto* status = window.findChild<QLabel*>(QStringLiteral("launcherStatus"));
    const auto detail = QStringLiteral("索引待更新\r\n保留快照");
    window.resize(900, 450);
    window.setStatus(detail);
    check("底栏状态单行显示，悬停保留明细",
          status && status->text() == QStringLiteral("索引待更新 · 保留快照") && status->toolTip() == detail);
    const auto query = [&](const QString& text) {
        input->setText(text);
        window.flushSearch();
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    };
    const auto appRows = [&](const QString& word, const QString& title) {
        query(word);
        int count = 0;
        for (int i = 0; i < window.resultCount(); ++i) {
            const auto& row = window.resultAt(i);
            if (row.kind != SearchResult::App || row.title != title) continue;
            ++count;
            if (word == QLatin1String("host")) window.resultAction(i, true);
        }
        return count;
    };
    check("首批系统入口按中文和英文别名可查",
          appRows("host", "Hosts 文件") == 1 && appRows("env", "环境变量") == 1
          && appRows("compmgmt", "计算机管理") == 1 && appRows("resmon", "资源监视器") == 1
          && appRows("explorer", "文件资源管理器") == 1
          && appRows("optionalfeatures", "启用或关闭 Windows 功能") == 1
          && appRows("optional features", "可选功能") == 1
          && appRows("defender", "Windows 安全中心") == 1 && appRows("proxy", "系统代理") == 1
          && appRows("bluetooth", "蓝牙") == 1 && appRows("printers", "打印机和扫描仪") == 1
          && appRows("系统剪贴板", "系统剪贴板设置") == 1);
    const auto hasNativeIcon = [&](const SearchResult& row) {
        const QSize size(28, 28);
        const auto shown = row.icon.pixmap(size).toImage();
        const auto letter = Utils::letterIcon(row.title, QColor(31, 141, 160)).pixmap(size).toImage();
        return !shown.isNull() && shown != letter;
    };
    if (!iconFixture.aumid.isEmpty()) {
        query(iconFixture.name);
        bool foundIcon = false;
        for (int i = 0; i < window.resultCount(); ++i) {
            const auto& row = window.resultAt(i);
            if (row.kind == SearchResult::App && row.extra == iconFixture.launchPath)
                foundIcon = row.appIconPath.isEmpty() && hasNativeIcon(row);
        }
        check("打包应用旧索引图标丢失时从 Windows Shell 补图", foundIcon);
    }
    const auto recycleBin = SysTools::systemEntry(QStringLiteral("recycle-bin"));
    check("回收站按中文、拼音、首字母和英文可查",
          appRows("回收站", recycleBin.name) == 1 && appRows("huishouzhan", recycleBin.name) == 1
          && appRows("hsz", recycleBin.name) == 1 && appRows("recycle bin", recycleBin.name) == 1);
    query(QStringLiteral("recycle bin"));
    bool recycleBinHasIcon = false;
    for (int i = 0; i < window.resultCount(); ++i) {
        const auto& row = window.resultAt(i);
        if (row.kind == SearchResult::App && row.systemId == recycleBin.systemId) {
            recycleBinHasIcon = row.target == recycleBin.target && hasNativeIcon(row);
            window.resultAction(i, true);
            break;
        }
    }
    const auto pinnedBin = PinnedApps::fromTarget(QStringLiteral("system:recycle-bin"));
    check("回收站使用原生图标和可固定的系统入口",
          recycleBinHasIcon && recycleBin.target == QLatin1String("shell:RecycleBinFolder")
          && SysTools::launchCommand(recycleBin).target == recycleBin.target
          && PinnedApps::isPinned(pinnedBin) && PinnedApps::targetExists(pinnedBin)
          && !PinnedApps::canRunAdmin(pinnedBin) && PinnedApps::revealLabel(pinnedBin).isEmpty()
          && !PinnedApps::supportsTarget(QStringLiteral("shell:unknown")));
    if (hasTerminal)
        check("注册的 Windows 终端使用独立别名", appRows("terminal", "Windows 终端") == 1);
    else
        check("本机无 Windows 终端注册项时不显示入口", appRows("terminal", "Windows 终端") == 0);
    const auto terminalFixture = SysTools::mergeApps({staleTerminal});
    check("Windows 终端注册条目保留原始 AUMID 并补全别名",
          terminalFixture.first().name == QStringLiteral("Windows 终端")
          && SysTools::aliasMatches(terminalFixture.first(), QStringLiteral("终端"))
          && terminalFixture.first().target.endsWith(QLatin1String("fixture!App")));
    const auto hosts = PinnedApps::fromTarget(QStringLiteral("system:hosts"));
    const auto settings = PinnedApps::fromTarget(QStringLiteral("ms-settings:clipboard"));
    check("Hosts 从搜索固定后保留系统动作及管理员编辑，普通文件维持原资格",
          PinnedApps::isPinned(hosts) && PinnedApps::targetExists(hosts)
          && PinnedApps::canRunAdmin(hosts) && !PinnedApps::add(hosts)
          && !PinnedApps::supportsTarget(SysTools::systemEntry(QStringLiteral("hosts")).target));
    QTemporaryFile hostsFixture(Utils::dataDir() + QStringLiteral("/hosts fixture-XXXXXX"));
    const bool madeFixture = hostsFixture.open();
    auto hostsEntry = SysTools::systemEntry(QStringLiteral("hosts"));
    hostsEntry.target = hostsFixture.fileName();
    const auto editor = SysTools::launchCommand(hostsEntry);
    check("Hosts 通过系统记事本打开，含空格路径作为一个参数",
          madeFixture && QFileInfo(editor.target).fileName() == QStringLiteral("notepad.exe")
          && QFileInfo::exists(editor.target)
          && editor.args == QStringLiteral("\"%1\"").arg(QDir::toNativeSeparators(hostsFixture.fileName())));
    check("设置 URI 固定并重新加载，拒绝未知 URI 和裸管理单元路径",
          PinnedApps::add(settings) && PinnedApps::isPinned(settings) && !PinnedApps::add(settings)
          && !PinnedApps::supportsTarget(QStringLiteral("ms-settings:unknown"))
          && !PinnedApps::supportsTarget(SysTools::systemEntry(QStringLiteral("compmgmt.msc")).target));
    if (!packagedTarget.isEmpty()) {
        const auto packaged = PinnedApps::fromTarget(packagedTarget);
        check("真实注册应用按 AUMID 固定和重载，重复固定被拦截",
              PinnedApps::add(packaged) && PinnedApps::isPinned(packaged) && !PinnedApps::add(packaged)
              && PinnedApps::targetExists(packaged) && PinnedApps::revealLabel(packaged) == QStringLiteral("打开应用列表"));
    }
    const auto missing = PinnedApps::fromTarget(QStringLiteral("shell:AppsFolder\\Hotaru.Fixture.Missing!App"));
    auto unavailable = PinnedApps::config();
    auto retained = missing;
    const auto cell = PinnedApps::firstFreeCell(unavailable);
    retained.gridRow = cell.y();
    retained.gridColumn = cell.x();
    unavailable.pinnedApps << retained;
    check("缺失 AppsFolder 应用保留格位并拒绝启动",
          !PinnedApps::supportsTarget(missing.targetPath) && PinnedApps::saveConfig(unavailable)
          && PinnedApps::isPinned(missing) && !PinnedApps::targetExists(missing) && !PinnedApps::launch(missing));
    QFile savedPins(PinnedApps::configPath());
    auto storedPins = savedPins.open(QIODevice::ReadOnly)
        ? QJsonDocument::fromJson(savedPins.readAll()).object() : QJsonObject{};
    savedPins.close();
    auto storedItems = storedPins.value(QStringLiteral("pinnedApps")).toArray();
    const auto reloadedPins = PinnedApps::config().pinnedApps;
    check("系统固定项使用旧版可读类型并能恢复原有动作与格位",
          storedItems.size() >= 3 && storedItems.size() == reloadedPins.size()
          && std::all_of(storedItems.begin(), storedItems.end(), [](const auto& value) {
              return value.toObject().value(QStringLiteral("targetType")).toString() == QLatin1String("lnk");
          }) && std::all_of(reloadedPins.begin(), reloadedPins.end(), [](const auto& app) {
              return PinnedApps::isSystemTarget(app);
          }) && std::any_of(reloadedPins.begin(), reloadedPins.end(), [&](const auto& app) {
              return app.id == retained.id && app.gridRow == cell.y() && app.gridColumn == cell.x();
          }));
    if (!storedItems.isEmpty()) {
        for (int i = 0; i < storedItems.size(); ++i) {
            auto item = storedItems.at(i).toObject();
            item.insert(QStringLiteral("targetType"), PinnedApps::fromTarget(item.value(QStringLiteral("targetPath")).toString()).targetType);
            storedItems.replace(i, item);
        }
        storedPins.insert(QStringLiteral("pinnedApps"), storedItems);
    }
    const auto earlyConfig = QJsonDocument(storedPins).toJson();
    const bool seededOldTypes = !storedItems.isEmpty() && savedPins.open(QIODevice::WriteOnly)
        && savedPins.write(earlyConfig) == earlyConfig.size();
    savedPins.close();
    const auto migratedPins = PinnedApps::config().pinnedApps;
    const auto migratedBytes = savedPins.open(QIODevice::ReadOnly) ? savedPins.readAll() : QByteArray{};
    savedPins.close();
    const auto migratedItems = QJsonDocument::fromJson(migratedBytes).object().value(QStringLiteral("pinnedApps")).toArray();
    check("早期开发版的系统类型自动迁移为可回退配置",
          seededOldTypes && migratedPins.size() == reloadedPins.size() && migratedItems.size() == storedItems.size()
          && std::all_of(migratedItems.begin(), migratedItems.end(), [](const auto& value) {
              return value.toObject().value(QStringLiteral("targetType")).toString() == QLatin1String("lnk");
          }));
    check("恢复隔离固定项", PinnedApps::save({}));
    query(QStringLiteral("calc"));
    int calcRows = 0;
    bool shortcutFirst = false;
    bool sawAction = false;
    for (int i = 0; i < window.resultCount(); ++i) {
        const auto& row = window.resultAt(i);
        if (row.isSection || !row.actionable)
            continue;
        if (!sawAction) {
            shortcutFirst = row.kind == SearchResult::QuickSearch || row.title == quick.name;
            sawAction = true;
        }
        if (row.kind == SearchResult::App && row.target == calculator.target)
            ++calcRows;
    }
    check("精确快捷搜索是首个可执行结果", shortcutFirst);
    check("同路径的系统应用和开始菜单副本只显示一项", calcRows == 1);
    query(QStringLiteral("cmd.exe"));
    bool cmdFirst = false;
    for (int i = 0; i < window.resultCount(); ++i) {
        const auto& row = window.resultAt(i);
        if (!row.isSection && row.actionable) {
            cmdFirst = row.kind == SearchResult::App
                && QFileInfo(row.target).fileName().compare(QStringLiteral("cmd.exe"), Qt::CaseInsensitive) == 0;
            break;
        }
    }
    check("系统程序扩展名别名排在网页兜底之前", cmdFirst);

    for (const auto& word : {QStringLiteral("clip"), QStringLiteral("jtb"),
             QStringLiteral("json {}"), QStringLiteral("b64 Zg=="), QStringLiteral("windows"),
             QStringLiteral("reg clean"), QStringLiteral("init java"), QStringLiteral("path add X"),
             QStringLiteral("sleep"), QStringLiteral("shutdown /s")}) {
        query(word);
        bool intercepted = false;
        for (int i = 0; i < window.resultCount(); ++i) {
            const auto& row = window.resultAt(i);
            intercepted |= row.target.startsWith(QLatin1String("clip:")) ||
                row.target.startsWith(QLatin1String("power:")) || row.target.startsWith(QLatin1String("tool:")) ||
                row.title.startsWith(QStringLiteral("当前剪贴板 ·"));
        }
        check((QStringLiteral("未注册的命令按普通搜索：") + word).toUtf8().constData(), !intercepted);
    }
    query(QStringLiteral("@"));
    bool noPeerMessage = false;
    for (int i = 0; i < window.resultCount(); ++i)
        noPeerMessage |= window.resultAt(i).title == QStringLiteral("没有可发送的已配对设备");
    check("直属文件插件未加载时 @ 保持普通搜索", !noPeerMessage);
    auto* list = window.findChild<QListWidget*>(QStringLiteral("list"));
    input->setText(QStringLiteral("旧查询"));
    window.flushSearch();
    input->setText(QStringLiteral("calc"));
    window.flushSearch();
    int selected = -1;
    for (int i = 0; i < window.resultCount(); ++i)
        if (window.resultAt(i).kind == SearchResult::App && window.resultAt(i).target == calculator.target)
            selected = i;
    if (list && selected >= 0)
        list->setCurrentRow(selected);
    for (int i = 0; i < 2; ++i) {
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    }
    check("旧查询的异步返回不重置当前选择", list && selected >= 0 && list->currentRow() == selected);

    const auto countFiles = [&window] {
        int count = 0;
        for (int i = 0; i < window.resultCount(); ++i)
            count += window.resultAt(i).kind == SearchResult::File;
        return count;
    };
    const auto moreRow = [&window] {
        for (int i = 0; i < window.resultCount(); ++i)
            if (window.resultAt(i).target == QLatin1String("file-results:more"))
                return i;
        return -1;
    };
    const auto press = [input](int key) {
        QKeyEvent event(QEvent::KeyPress, key, Qt::NoModifier);
        QCoreApplication::sendEvent(input, &event);
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    };
    query(QStringLiteral("exact-eight-paging"));
    check("恰好八条时没有更多入口", countFiles() == 8 && moreRow() < 0);
    query(QStringLiteral("paging"));
    check("综合搜索保留八条预览并提供更多入口", countFiles() == 8 && moreRow() >= 0);
    if (list && moreRow() >= 0) {
        list->setCurrentRow(moreRow());
        press(Qt::Key_Return);
        check("更多文件首批四十条", countFiles() == 40 && moreRow() >= 0);
        if (moreRow() >= 0) {
            list->setCurrentRow(moreRow());
            press(Qt::Key_Return);
        }
        check("继续浏览可到末尾", countFiles() == 48 && moreRow() < 0);
        press(Qt::Key_Escape);
        check("Esc 恢复查询与更多入口的选择", input->text() == QStringLiteral("paging")
              && countFiles() == 8 && moreRow() >= 0 && list->currentRow() == moreRow());
    }
    const auto hasResult = [&window](const QString& text) {
        for (int i = 0; i < window.resultCount(); ++i)
            if (window.resultAt(i).target == text || window.resultAt(i).extra == text)
                return true;
        return false;
    };
    QSettings searchConfig(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    searchConfig.setValue("search/filePreview", 12);
    query(QStringLiteral("paging "));
    check("文件预览支持十二条", countFiles() == 12 && moreRow() >= 0);
    searchConfig.setValue("search/filePreview", 20);
    searchConfig.setValue("search/webFallback", "empty");
    query(QStringLiteral("paging"));
    check("文件预览支持二十条，存在文件时隐藏网页兜底",
          countFiles() == 20 && !hasResult("search-engine"));
    query(QStringLiteral("hotaru-unmatched-fixture-word"));
    check("文件异步查询为空才显示网页兜底", hasResult("search-engine"));
    query(QStringLiteral("calc"));
    check("快捷搜索及应用已有匹配时不显示网页兜底", !hasResult("search-engine"));
    query(QStringLiteral("calc paging | 图片"));
    check("带竖线的自定义关键字保留直达", !hasResult("file-results:back"));
    searchConfig.setValue("search/webFallback", "off");
    query(QStringLiteral("hotaru-unmatched-fixture-word"));
    check("关闭时无匹配也不显示网页兜底", !hasResult("search-engine"));
    searchConfig.setValue("search/showTypeFilter", false);
    query(QStringLiteral("paging | wj"));
    check("启动器仅通过指令使用筛选，旧入口配置不影响类型语法与分页",
          !window.findChild<QToolButton*>(QStringLiteral("launcherFileFilter")) && hasResult("file-results:back")
          && countFiles() == 40 && moreRow() >= 0);
    if (list && moreRow() >= 0) {
        list->setCurrentRow(moreRow());
        press(Qt::Key_Return);
        check("继续加载保持文件类型", countFiles() == 48);
        press(Qt::Key_Escape);
        check("清除明确类型可恢复综合查询", input->text() == QStringLiteral("paging") && countFiles() == 20);
    }
    searchConfig.setValue("search/defaultFileType", "dir");
    if (list && moreRow() >= 0) {
        list->setCurrentRow(moreRow());
        press(Qt::Key_Return);
        check("查看更多应用默认类型", countFiles() == 0 && hasResult("file-results:back"));
        press(Qt::Key_Escape);
    }
    input->setText(QStringLiteral("paging type:file"));
    window.flushSearch();
    input->setText(QStringLiteral("paging type:dir"));
    window.flushSearch();
    for (int i = 0; i < 3; ++i) {
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    }
    check("快速切换类型时旧分页结果不进入当前列表", countFiles() == 0 && hasResult("file-results:back"));
    searchConfig.setValue(QLatin1String(FileFilters::enabledKey), false);
    query(QStringLiteral("paging type:file"));
    check("关闭文件筛选后类型指令按普通文字搜索", !hasResult("file-results:back") && countFiles() == 0);
    query(QStringLiteral("paging ext:txt"));
    check("关闭文件筛选后后缀指令按普通文字搜索", countFiles() == 0);
    query(QStringLiteral("path:T:/ paging"));
    check("关闭文件筛选后原有路径语法仍可用", countFiles() == 20);
    searchConfig.remove(QLatin1String(FileFilters::enabledKey));
    for (const auto& key : {"search/filePreview", "search/webFallback", "search/showTypeFilter", "search/defaultFileType"})
        searchConfig.remove(key);
    query(QStringLiteral("paging "));
    if (QGuiApplication::platformName() == QLatin1String("offscreen")) {
        window.show();
        const auto iconFor = [&window](const QString& key) {
            for (int i = 0; i < window.resultCount(); ++i)
                if (window.resultAt(i).target == key || window.resultAt(i).extra == key)
                    return window.resultAt(i).icon;
            return QIcon();
        };
        const auto visibleGlyph = [](const QIcon& icon, qreal scale) {
            const auto pixmap = icon.pixmap(QSize(20, 20), scale);
            const auto image = pixmap.toImage();
            const auto ink = Theme::launcherColor("text");
            int inkPixels = 0;
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x) {
                    const QColor pixel = image.pixelColor(x, y);
                    if (pixel.alpha() >= 155 && qAbs(pixel.lightness() - ink.lightness()) <= 4)
                        ++inkPixels;
                }
            return image.width() == qRound(20 * scale) && image.height() == qRound(20 * scale)
                && inkPixels > 4 && image.pixelColor(0, 0).alpha() == 0;
        };
        const auto* gear = window.findChild<QToolButton*>(QStringLiteral("hotaruSettings"));
        auto* addPage = window.findChild<QToolButton*>(QStringLiteral("launcherAddPage"));
        const auto* clipboardBack = window.findChild<QToolButton*>(QStringLiteral("clipHistoryBack"));
        bool glyphs = gear && addPage && clipboardBack;
        const auto originalMode = Theme::current();
        const QString shots = qEnvironmentVariable("HOTARU_SEARCH_AUDIT_DIR");
        for (const auto mode : {Theme::Mode::Light, Theme::Mode::Dark}) {
            Theme::setMode(mode);
            query(QStringLiteral("paging"));
            const auto more = iconFor("file-results:more");
            const auto web = iconFor("search-engine");
            if (!shots.isEmpty() && list) {
                list->scrollToBottom();
                const auto name = mode == Theme::Mode::Light ? QStringLiteral("search-light.png")
                                                            : QStringLiteral("search-dark.png");
                check("保存搜索结果图标验收截图",
                      QDir().mkpath(shots) && window.grab().save(QDir(shots).filePath(name)));
                query(QStringLiteral("host"));
                if (list->currentItem()) {
                    const auto row = list->visualItemRect(list->currentItem());
                    const QPoint pos(row.right() - 65, row.center().y());
                    auto* viewport = list->viewport();
                    QMouseEvent move(QEvent::MouseMove, pos, viewport->mapToGlobal(pos),
                                     Qt::NoButton, Qt::NoButton, Qt::NoModifier);
                    QCoreApplication::sendEvent(viewport, &move);
                    const auto hoverName = mode == Theme::Mode::Light ? QStringLiteral("hover-light.png")
                                                                    : QStringLiteral("hover-dark.png");
                    check("保存定位图标悬停验收截图", window.grab().save(QDir(shots).filePath(hoverName)));
                    QEvent leave(QEvent::Leave);
                    QCoreApplication::sendEvent(viewport, &leave);
                }
            }
            query(QStringLiteral("paging type:file"));
            const auto back = iconFor("file-results:back");
            query(QStringLiteral("rescan"));
            const auto refresh = iconFor("rescan");
            if (addPage && clipboardBack) {
                const QIcon icons[] = {more, web, back, refresh, addPage->icon(), clipboardBack->icon()};
                for (const qreal scale : {1., 1.5, 2.})
                    for (size_t i = 0; i < std::size(icons); ++i)
                        if (!visibleGlyph(icons[i], scale)) {
                            glyphs = false;
                            std::printf("  图标 %zu，缩放 %.1f，%s\n", i + 1, scale, Theme::name(mode));
                        }
            }
        }
        Theme::setMode(originalMode);
        check("清晰线框适配浅深色和 100%／150%／200% 缩放", glyphs);
        const QToolButton* controls[] = {gear, addPage, clipboardBack};
        check("设置、返回及新增页支持键盘焦点和辅助名称",
              std::all_of(std::begin(controls), std::end(controls), [](const QToolButton* button) {
                  return button && button->focusPolicy() == Qt::StrongFocus && !button->accessibleName().isEmpty();
              }));
        query(QString());
        const auto beforePages = PinnedApps::config();
        if (addPage) {
            QKeyEvent down(QEvent::KeyPress, Qt::Key_Space, Qt::NoModifier);
            QKeyEvent up(QEvent::KeyRelease, Qt::Key_Space, Qt::NoModifier);
            QCoreApplication::sendEvent(addPage, &down);
            QCoreApplication::sendEvent(addPage, &up);
        }
        check("新增页面的线框按钮支持键盘激活",
              PinnedApps::pageCount(PinnedApps::config()) == PinnedApps::pageCount(beforePages) + 1);
        PinnedApps::saveConfig(beforePages);
        window.show();
        query(QStringLiteral("name:exact-eight-paging-00.txt"));
        const bool before = countFiles() == 1;
        {
            QSettings settings(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
            settings.setValue("index/deep", false);
            settings.setValue("index/refreshHours", 0);
        }
        auto& index = FileIndexer::instance();
        index.reindexAsync(true);
        check("正在刷新时底栏只显示当前操作",
              status && status->text() == QStringLiteral("正在更新文件索引"));
        for (int i = 0; i < 3; ++i) {
            QThreadPool::globalInstance()->waitForDone();
            QCoreApplication::processEvents();
        }
        check("关闭深索引后自动更新当前文件查询", before && index.deepCount() == 0 && countFiles() == 0
              && input->text() == QStringLiteral("name:exact-eight-paging-00.txt"));
        QString error;
        check("清缓存后磁盘快照移除", index.clearCache(&error)
              && !QFileInfo::exists(Utils::dataDir() + "/deepindex.dat"));
        window.hide();
    }

    SettingsDialog dialog;
    dialog.openAt(1);
    const auto findButton = [&dialog](const QString& title) -> QPushButton* {
        for (auto* button : dialog.findChildren<QPushButton*>())
            if (button->text() == title)
                return button;
        return nullptr;
    };
    auto* tabs = dialog.findChild<QTabBar*>(QStringLiteral("pluginCategoryTabs"));
    auto* pluginHome = tabs ? tabs->parentWidget() : nullptr;
    const auto groups = dialog.findChildren<QToolButton*>(QStringLiteral("pluginGroupToggle"));
    QToolButton* services = nullptr;
    QToolButton* features = nullptr;
    for (auto* group : groups) {
        if (group->text() == QStringLiteral("基础服务")) services = group;
        if (group->text() == QStringLiteral("功能插件")) features = group;
    }
    const auto twoColumnCards = [pluginHome](QToolButton* group, int expected) {
        if (!group) return false;
        const auto cards = group->parentWidget()->findChildren<QFrame*>(QStringLiteral("pluginCard"));
        int visible = 0;
        for (auto* card : cards) {
            if (!card->isVisibleTo(pluginHome)) continue;
            const auto* badge = card->findChild<QLabel*>(QStringLiteral("hotaruNativeBadge"));
            if (badge && badge->text() != QStringLiteral("Hotaru直属")) return false;
            auto* grid = qobject_cast<QGridLayout*>(card->parentWidget()->layout());
            if (!grid || grid->indexOf(card) < 0) return false;
            int row, column, rowSpan, columnSpan;
            grid->getItemPosition(grid->indexOf(card), &row, &column, &rowSpan, &columnSpan);
            if (row != visible / 2 || column != visible % 2 || rowSpan != 1 || columnSpan != 1)
                return false;
            ++visible;
        }
        return visible == expected;
    };
    const auto visibleCards = [&](int serviceCount, int featureCount) {
        return twoColumnCards(services, serviceCount) && twoColumnCards(features, featureCount);
    };
    const auto installedCount = [](QToolButton* group) {
        return group ? group->parentWidget()->findChildren<QFrame*>(QStringLiteral("pluginCard")).size() : 0;
    };
    const auto serviceCount = installedCount(services), featureCount = installedCount(features);
    check("插件主页面保留官方仓库和本地导入入口，不显示来源切换栏",
        findButton(QStringLiteral("官方仓库")) && findButton(QStringLiteral("导入本地插件")) &&
        !dialog.findChild<QTabBar*>(QStringLiteral("pluginSourceTabs")) &&
        !dialog.findChild<QDialog*>(QStringLiteral("pluginRepositoryDialog")));
    check("全部默认展开两个分类，组内用两列卡片",
        tabs && tabs->count() == 3 && tabs->tabText(0) == QStringLiteral("全部") &&
        tabs->tabText(1) == QStringLiteral("基础服务") && tabs->tabText(2) == QStringLiteral("功能插件") &&
        services && features && services->isVisibleTo(pluginHome) && features->isVisibleTo(pluginHome) &&
        services->arrowType() == Qt::DownArrow && features->arrowType() == Qt::DownArrow &&
        visibleCards(serviceCount, featureCount));
    if (tabs && services && features) {
        services->toggle();
        bool collapseWorks = services->arrowType() == Qt::RightArrow && visibleCards(0, featureCount);
        features->toggle();
        collapseWorks = collapseWorks && features->arrowType() == Qt::RightArrow && visibleCards(0, 0);
        tabs->setCurrentIndex(1);
        collapseWorks = collapseWorks && !services->isVisibleTo(pluginHome) && visibleCards(serviceCount, 0);
        tabs->setCurrentIndex(2);
        collapseWorks = collapseWorks && !features->isVisibleTo(pluginHome) && visibleCards(0, featureCount);
        tabs->setCurrentIndex(0);
        collapseWorks = collapseWorks && visibleCards(0, 0);
        services->toggle();
        collapseWorks = collapseWorks && visibleCards(serviceCount, 0);
        features->toggle();
        check("分类可独立折叠，单独标签完整显示，返回全部保留折叠状态",
            collapseWorks && visibleCards(serviceCount, featureCount));
    } else {
        check("分类可独立折叠，单独标签完整显示，返回全部保留折叠状态", false);
    }
    auto* compatibility = findButton(QStringLiteral("ltool 兼容插件"));
    check("插件首页可进入兼容子页", compatibility != nullptr);
    if (compatibility)
        compatibility->click();
    check("兼容子页有返回插件首页的入口", findButton(QStringLiteral("返回插件首页")) != nullptr);
    if (QCoreApplication::arguments().contains(QStringLiteral("--compat-fixtures"))) {
        // 测试入口的数据目录已经隔离；插件目录由调用方预先布置，全程只读。
        PluginHost::prepareShortcuts();
        const auto hasTarget = [&](const QString& target) {
            for (int i = 0; i < window.resultCount(); ++i)
                if (window.resultAt(i).target == target) return true;
            return false;
        };
        query(QStringLiteral("b64 Zg=="));
        check("实际加载的 Base64 注册带参搜索", hasTarget(QStringLiteral("tool:base64")));
        query(QStringLiteral("windows"));
        check("已禁用的用户名插件不注册直达", !hasTarget(QStringLiteral("tool:user")));
        query(QStringLiteral("reg"));
        check("无效注册表插件不注册直达", !hasTarget(QStringLiteral("tool:registry")));
        query(QStringLiteral("clipboard"));
        check("遗留剪贴板 DLL 不扫描或加载", !PluginHost::meta(QStringLiteral("clipboard")) &&
            !PluginHost::plugin(QStringLiteral("clipboard")) && !hasTarget(QStringLiteral("tool:clipboard")));
        query(QStringLiteral("b64 Zg=="));
        if (list && hasTarget(QStringLiteral("tool:base64"))) {
            QSettings config(QDir(Utils::dataDir()).filePath(QStringLiteral("config.ini")), QSettings::IniFormat);
            config.setValue(QStringLiteral("store/pendingRemove"), QStringList{QStringLiteral("ltool-base64.dll")});
            config.sync();
            QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QCoreApplication::sendEvent(input, &enter);
            check("旧结果执行前拒绝待卸载插件并刷新", !hasTarget(QStringLiteral("tool:base64")));
        } else {
            check("待卸载测试能选中实际结果", false);
        }
    }

    if (QGuiApplication::platformName() == QStringLiteral("offscreen")) {
        bool servicesStopped = false;
        QPointer<SettingsDialog> settings;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, qApp, [] { QCoreApplication::exit(3); });
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, &window, [&] {
            servicesStopped = !settings;
        });
        QTimer::singleShot(0, &window, [&] {
            window.openSettings();
            for (auto* widget : QApplication::topLevelWidgets()) {
                if (auto* candidate = qobject_cast<SettingsDialog*>(widget); candidate && candidate->isVisible())
                    settings = candidate;
            }
            check("设置窗口打开后可发起退出", bool(settings));
            if (!settings) { QCoreApplication::exit(3); return; }
            QDialog modal(settings);
            modal.setModal(true);
            modal.show();
            window.requestQuit();
            window.requestQuit();
            check("有模态窗口时暂不弹退出确认", !settings->findChild<QMessageBox*>());
            modal.close();
            QTimer::singleShot(220, &window, [&] {
                auto* prompt = settings ? settings->findChild<QMessageBox*>() : nullptr;
                check("模态窗口关闭后出现退出确认", prompt && prompt->isVisible());
                if (!prompt) { QCoreApplication::exit(3); return; }
                QStringList labels;
                for (const auto* button : prompt->buttons()) labels << button->text();
                check("退出确认只显示是否退出及确认取消", prompt->text() == QStringLiteral("是否退出 Hotaru？") &&
                    labels.size() == 2 && labels.contains(QStringLiteral("确认")) && labels.contains(QStringLiteral("取消")));
                window.requestQuit();
                check("重复退出只复用一个弹窗", settings->findChildren<QMessageBox*>().size() == 1);
                prompt->defaultButton()->click();
                check("取消后保留设置窗口", settings && settings->isVisible());
                QTimer::singleShot(0, &window, [&] {
                    window.requestQuit();
                    if (!settings) { QCoreApplication::exit(3); return; }
                    for (auto* box : settings->findChildren<QMessageBox*>()) {
                        if (!box->isVisible()) continue;
                        for (auto* button : box->buttons()) {
                            if (box->buttonRole(button) == QMessageBox::AcceptRole) {
                                button->click();
                                return;
                            }
                        }
                    }
                    QCoreApplication::exit(3);
                });
            });
        });
        timeout.start(3500);
        const int exitCode = QCoreApplication::exec();
        check("确认退出先销毁设置，再退出应用", exitCode == 0 && servicesStopped);
    }
    return failures ? 1 : 0;
}
