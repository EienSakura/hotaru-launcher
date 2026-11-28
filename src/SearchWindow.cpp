#include "SearchWindow.h"
#include "BuildChannel.h"
#include "platform/ProcInfo.h"
#include "platform/Launch.h"
#include "platform/Paths.h"

#include "CaptureHistory.h"
#include "ClipboardStore.h"
#include "FileTools.h"
#include "FileIndexer.h"
#include "FileFilters.h"
#include "SettingsDialog.h"
#include "LauncherTheme.h"
#include "SysTools.h"
#include "PluginHost.h"
#include "HotaruNativeHost.h"
#include "PinnedApps.h"
#include "LauncherGrid.h"
#include "LauncherSkin.h"
#include <QFileDialog>
#include <QWindow>
#include <QInputDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QContextMenuEvent>
#include <QSignalBlocker>
#include "Pinyin.h"
#include "Utils.h"
#include "WebShortcuts.h"

#include <QtConcurrent/QtConcurrentRun>
#include <QApplication>
#include <QActionGroup>
#include <QEventLoop>
#include <QClipboard>
#include <QComboBox>
#include <QCursor>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QFontMetrics>
#include <QFutureWatcher>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QIconEngine>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLinearGradient>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QTextLayout>
#include <QToolTip>
#include <utility>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScreen>
#include <QSettings>
#include <QScrollBar>
#include <QScrollArea>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

#include <windows.h>
#include <dwmapi.h>

namespace {

enum class ActionGlyph { Gear, Locate, Pin, Check, More, Globe, Back, Filter, Refresh, History, Add };

void drawGlyph(QPainter& p,const QRectF& box,ActionGlyph glyph)
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(box.center());
    const qreal scale = qMin(box.width(), box.height()) / 24;
    p.scale(scale, scale);
    p.setPen(QPen(Theme::launcherColor("text"), 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    const auto line = [&p](qreal x1, qreal y1, qreal x2, qreal y2) {
        p.drawLine(QPointF(x1, y1), QPointF(x2, y2));
    };
    const auto polyline = [&p](const QPolygonF& points) { p.drawPolyline(points); };
    switch (glyph) {
    case ActionGlyph::Gear:
        p.drawEllipse(QPointF(), 6.8, 6.8);
        p.drawEllipse(QPointF(), 2.6, 2.6);
        for (int i = 0; i < 8; ++i) {
            line(0, -7, 0, -9);
            p.rotate(45);
        }
        break;
    case ActionGlyph::Locate:
        p.drawEllipse(QPointF(), 6.8, 6.8);
        p.drawEllipse(QPointF(), 2, 2);
        for (int i = 0; i < 4; ++i) {
            line(0, -10, 0, -6.8);
            p.rotate(90);
        }
        break;
    case ActionGlyph::Pin:
        polyline({{-5,-8}, {5,-8}, {4,-1}, {7,2}, {-7,2}, {-4,-1}, {-5,-8}});
        line(0, 2, 0, 9);
        break;
    case ActionGlyph::Check:
        polyline({{-7,0}, {-2,5}, {8,-6}});
        break;
    case ActionGlyph::More:
        line(-9, -6, 8, -6);
        line(-9, 0, 0, 0);
        line(-9, 6, 0, 6);
        line(3, 3, 10, 3);
        line(6.5, -0.5, 6.5, 6.5);
        break;
    case ActionGlyph::Globe:
        p.drawEllipse(QPointF(), 8.5, 8.5);
        p.drawEllipse(QPointF(), 3.8, 8.5);
        line(-8.5, 0, 8.5, 0);
        break;
    case ActionGlyph::Back:
        line(-7, 0, 8, 0);
        polyline({{-1,-6}, {-7,0}, {-1,6}});
        break;
    case ActionGlyph::Filter:
        line(-8, -6, 8, -6);
        line(-6, 0, 6, 0);
        line(-3, 6, 3, 6);
        break;
    case ActionGlyph::Refresh:
        p.drawArc(QRectF(-8, -8, 16, 16), 35 * 16, 305 * 16);
        polyline({{9,-8}, {7,-2}, {1,-3}});
        break;
    case ActionGlyph::History:
        p.drawArc(QRectF(-8, -8, 16, 16), 215 * 16, 305 * 16);
        polyline({{-8,-8}, {-8,-2}, {-2,-2}});
        polyline({{0,-4}, {0,0}, {4,2}});
        break;
    case ActionGlyph::Add:
        line(-6, 0, 6, 0);
        line(0, -6, 0, 6);
        break;
    }
    p.restore();
}

class LauncherGlyphEngine : public QIconEngine {
public:
    explicit LauncherGlyphEngine(ActionGlyph glyph) : m_glyph(glyph) {}
    QIconEngine* clone() const override { return new LauncherGlyphEngine(m_glyph); }
    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State) override
    {
        painter->save();
        if (mode == QIcon::Disabled) painter->setOpacity(painter->opacity() * 0.5);
        drawGlyph(*painter, rect, m_glyph);
        painter->restore();
    }
    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        QPixmap result(size);
        result.fill(Qt::transparent);
        QPainter painter(&result);
        paint(&painter, QRect(QPoint(), size), mode, state);
        return result;
    }
    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override
    {
        auto result = pixmap(size * scale, mode, state);
        result.setDevicePixelRatio(scale);
        return result;
    }
private:
    ActionGlyph m_glyph;
};

QIcon glyphIcon(ActionGlyph glyph)
{
    return QIcon(new LauncherGlyphEngine(glyph));
}

class GearButton : public QToolButton {
public:
    using QToolButton::QToolButton;
    void paintEvent(QPaintEvent* event) override {
        QToolButton::paintEvent(event);QPainter p(this);
        // 分层透明窗口也保留完整命中面，不能只让齿轮线条接受点击。
        p.fillRect(rect(),QColor(0,0,0,1));
        drawGlyph(p,QRectF((width()-15)/2.,(height()-15)/2.,15,15),ActionGlyph::Gear);
    }
};
class PageBar : public QWidget {
public:
    explicit PageBar(QWidget* parent):QWidget(parent)
    {
        setObjectName("hotaruPages");
        setMouseTracking(true);
        setCursor(Qt::PointingHandCursor);
        auto* add = new QToolButton(this);
        add->setObjectName(QStringLiteral("launcherAddPage"));
        add->setAccessibleName(QStringLiteral("新建空白页"));
        add->setToolTip(QStringLiteral("新建空白页"));
        add->setFocusPolicy(Qt::StrongFocus);
        add->setGeometry(118, 0, 26, 28);
        add->setIcon(glyphIcon(ActionGlyph::Add));
        add->setIconSize(QSize(16, 16));
        Theme::bindLauncher(add,
            "QToolButton{background:transparent;border:1px solid transparent;border-radius:8px;}"
            "QToolButton:hover{background:@card;}QToolButton:focus{border-color:@accent;}");
        connect(add, &QToolButton::clicked, this, [this] { if (request) request(count, true); });
    }
    std::function<void(int,bool)> request;
    std::function<void()> removePage;
    int page=0,count=1;
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);p.setRenderHint(QPainter::Antialiasing);p.fillRect(rect(),QColor(0,0,0,1));
        QFont f=font();f.setPointSizeF(8);p.setFont(f);p.setPen(Theme::launcherColor("muted"));
        p.drawText(QRect(26,0,68,height()),Qt::AlignCenter,QStringLiteral("%1 / %2").arg(page+1,2,10,QLatin1Char('0')).arg(count,2,10,QLatin1Char('0')));
        const int y=height()/2;
        for (int direction:{-1,1}) {
            QColor c=Theme::launcherColor("text");if ((direction<0 && !page)||(direction>0 && page==count-1)) c.setAlpha(65);
            p.setPen(QPen(c,1.3,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
            const int x=direction<0?13:105;
            p.drawLine(x-direction*2,y-4,x+direction*2,y);p.drawLine(x+direction*2,y,x-direction*2,y+4);
        }
    }
    void mouseReleaseEvent(QMouseEvent* e) override {
        if (e->button()!=Qt::LeftButton || !rect().contains(e->pos()) || !request) return;
        if (e->pos().x()<26 && page>0) request(page-1,false);
        else if (e->pos().x()>=94 && e->pos().x()<118 && page<count-1) request(page+1,false);
        else if (e->pos().x()>=118) request(count,true);
    }
    void contextMenuEvent(QContextMenuEvent* e) override {
        QMenu menu(this);Theme::bindLauncherMenu(&menu);
        auto* remove=menu.addAction(QStringLiteral("删除当前页"));remove->setEnabled(count>1 && bool(removePage));
        if (menu.exec(e->globalPos())==remove && removePage) removePage();
    }
    void mouseMoveEvent(QMouseEvent* e) override {
        setToolTip(e->pos().x()>=118?QStringLiteral("新建空白页（可右键添加或跨页拖入）"):QStringLiteral("翻页 · 滚轮或 PageUp / PageDown；拖动至网格左右边缘停留可跨页"));
    }
};
QRect actionRect(const QRect& row,bool pin) {return {row.right()-(pin?43:83),row.center().y()-18,36,36};}
bool hasResultActions(const SearchResult& r) {return r.kind==SearchResult::App || r.kind==SearchResult::File || r.kind==SearchResult::PinnedApp;}

constexpr int kWindowWidth = 980;
constexpr int kRowHeight = 54;
constexpr int kClipboardRowPadding = 6;

QFont resultSubtitleFont(QFont font)
{
    font.setPointSizeF(8.5);
    font.setBold(false);
    return font;
}

bool isClipboardEntry(const QString& target)
{
    return target.startsWith(QLatin1String("clip:item:")) || target.startsWith(QLatin1String("clip:live:"));
}
constexpr int kSectionHeight = 28;
constexpr int kMaxVisibleRows = 12;   // 空查询的常用面板有 5 节，9 行只够看到两节

inline QIcon letterIcon(const QString& text, const QColor& color)
{
    return Utils::letterIcon(text, color);
}

QColor colorForKind(const QString& key)
{
    static const QColor palette[] = {
        QColor(63, 106, 224), QColor(46, 160, 88), QColor(214, 128, 15),
        QColor(136, 87, 229), QColor(214, 69, 69), QColor(31, 141, 160),
    };
    const size_t h = std::hash<QString>{}(key);
    return palette[h % (sizeof(palette) / sizeof(palette[0]))];
}

class ResultDelegate : public QStyledItemDelegate {
public:
    explicit ResultDelegate(SearchWindow* w, QListWidget* view)
        : QStyledItemDelegate(view), m_w(w), m_view(view) {}

    void setActionHover(const QModelIndex& index = {}, bool pin = false, const QString& hint = {})
    {
        m_view->viewport()->setToolTip(hint);
        if (m_hoverIndex == index && m_hoverPin == pin)
            return;
        const QModelIndex previous = m_hoverIndex;
        m_hoverIndex = index;
        m_hoverPin = pin;
        m_view->viewport()->setCursor(index.isValid() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        if (previous.isValid())
            m_view->update(previous);
        if (index.isValid() && index != previous)
            m_view->update(index);
    }

    void paint(QPainter* p, const QStyleOptionViewItem& opt,
               const QModelIndex& index) const override
    {
        const int i = index.data(Qt::UserRole).toInt();
        p->save();
        p->setRenderHint(QPainter::Antialiasing);

        if (i < 0) { // 分组标题
            QFont f = opt.font;
            f.setPointSizeF(8.5);
            f.setBold(true);
            p->setFont(f);
            p->setPen(Theme::launcherColor("sectionText"));
            p->drawText(opt.rect.adjusted(10, 0, -8, 0),
                        Qt::AlignVCenter | Qt::AlignLeft, index.data().toString());
            p->restore();
            return;
        }

        const SearchResult& r = m_w->resultAt(i);
        const QRect rr = opt.rect.adjusted(8, 2, -8, 2);
        const int actionWidth=hasResultActions(r)?88:0;

        if (opt.state & QStyle::State_Selected) {
            QPainterPath path;
            path.addRoundedRect(rr, 9, 9);
            p->fillPath(path, Theme::launcherColor("rowSel"));
        }

        const bool actionHovered = index == m_hoverIndex;
        if (actionWidth && (actionHovered || (opt.state & (QStyle::State_MouseOver | QStyle::State_Selected)))) {
            const auto drawAction = [&](bool pin, ActionGlyph glyph) {
                const auto button = actionRect(opt.rect, pin);
                if (actionHovered && pin == m_hoverPin) {
                    auto background = Theme::launcherColor("text");
                    background.setAlpha(38);
                    QPainterPath shape;
                    shape.addRoundedRect(button.adjusted(2, 2, -2, -2), 8, 8);
                    p->fillPath(shape, background);
                }
                drawGlyph(*p, QRectF(button.center().x() - 9, button.center().y() - 9, 18, 18), glyph);
            };
            if (!PinnedApps::revealLabel(m_w->resultPinnedApp(r)).isEmpty())
                drawAction(false, ActionGlyph::Locate);
            if (m_w->canPinResult(r)) {
                drawAction(true, PinnedApps::isPinned(m_w->resultPinnedApp(r)) ? ActionGlyph::Check : ActionGlyph::Pin);
            }
        }

        const QRect iconRect(rr.left() + 8, rr.center().y() - 14, 28, 28);
        if (!r.icon.isNull()) {
            r.icon.paint(p, iconRect);
        } else {
            QPainterPath path;
            path.addEllipse(iconRect);
            p->fillPath(path, Theme::launcherColor("badgeBg"));
            p->setPen(Qt::white);
            p->drawText(iconRect, Qt::AlignCenter, "?");
        }

        QFont f = opt.font;
        f.setPointSizeF(10.5);
        f.setBold(true);
        p->setFont(f);
        p->setPen(Theme::launcherColor(r.actionable ? "text" : "dim"));
        const QFontMetrics tfm(f);
        if (isClipboardEntry(r.target)) {
            const auto metaFont = resultSubtitleFont(opt.font);
            const QFontMetrics metaMetrics(metaFont);
            const int textX = rr.left() + 48;
            const int textWidth = qMax(1, rr.width() - 60);
            QString preview = r.title;
            preview.replace(QLatin1Char('\n'), QChar::LineSeparator);
            QTextLayout text(preview, f);
            QTextOption option;
            option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
            text.setTextOption(option);
            text.beginLayout();
            auto first = text.createLine();
            if (first.isValid()) {
                first.setLineWidth(textWidth);
                const int offset = first.textLength();
                const bool twoLines = offset < preview.size();
                const int previewHeight = tfm.height() * (twoLines ? 2 : 1);
                const int blockHeight = previewHeight + 2 + metaMetrics.height();
                const int top = rr.top() + qMax(0, (rr.height() - blockHeight) / 2);
                const QRect previewRect(textX, top, textWidth, previewHeight);
                p->save();
                p->setClipRect(previewRect, Qt::IntersectClip);
                first.draw(p, QPointF(textX, top));
                if (twoLines)
                    p->drawText(textX, top + tfm.height() + tfm.ascent(),
                                tfm.elidedText(preview.mid(offset).simplified(), Qt::ElideRight, textWidth));
                p->restore();
                p->setFont(metaFont);
                p->setPen(Theme::launcherColor("muted"));
                const QRect metaRect(textX, top + previewHeight + 2, textWidth, metaMetrics.height());
                p->drawText(metaRect, Qt::AlignLeft | Qt::AlignVCenter,
                            metaMetrics.elidedText(r.subtitle, Qt::ElideLeft, textWidth));
            }
            text.endLayout();
            p->restore();
            return;
        }
        const auto subtitleFont = resultSubtitleFont(opt.font);
        const QFontMetrics subtitleMetrics(subtitleFont);
        const int textWidth = qMax(1, rr.width() - 58 - actionWidth);
        constexpr int lineGap = 2;
        const int height = tfm.height() + (r.subtitle.isEmpty() ? 0 : lineGap + subtitleMetrics.height());
        const int top = rr.top() + qMax(0, (rr.height() - height) / 2);
        const int left = rr.left() + 48;
        p->drawText(QRect(left, top, textWidth, tfm.height()), Qt::AlignVCenter,
                    tfm.elidedText(r.title, Qt::ElideRight, textWidth));
        if (!r.subtitle.isEmpty()) {
            p->setFont(subtitleFont);
            p->setPen(Theme::launcherColor("muted"));
            p->drawText(QRect(left, top + tfm.height() + lineGap, textWidth, subtitleMetrics.height()),
                        Qt::AlignVCenter, subtitleMetrics.elidedText(r.subtitle, Qt::ElideMiddle, textWidth));
        }
        p->restore();
    }

    QSize sizeHint(const QStyleOptionViewItem& opt, const QModelIndex& index) const override
    {
        const int i = index.data(Qt::UserRole).toInt();
        if (i < 0) return {0, kSectionHeight};
        const auto& target = m_w->resultAt(i).target;
        if (!isClipboardEntry(target))
            return {0, kRowHeight};
        QFont titleFont = opt.font;
        titleFont.setPointSizeF(10.5);
        titleFont.setBold(true);
        // 两行内容之外始终为来源和时间留一行，避免缩放后底部被裁掉。
        return {0, qMax(kRowHeight, 2 * QFontMetrics(titleFont).height() +
                        QFontMetrics(resultSubtitleFont(opt.font)).height() + 2 + 2 * kClipboardRowPadding)};
    }

private:
    SearchWindow* m_w;
    QListWidget* m_view;
    QPersistentModelIndex m_hoverIndex;
    bool m_hoverPin = false;
};

// 全角→半角：中文输入法在"全角"下打出来的是 ＱＱ（U+FF31），和索引里 ASCII 的 "qq"
// 一个字符都对不上，界面上就变成"搜 QQ 搜不到应用"（2026-10-12 他报的这条）。
// U+FF01–U+FF5E 是 U+0021–U+007E 各加 0xFEE0，全角空格是 U+3000。
QString halfWidth(const QString& s)
{
    bool needs = false;
    for (const QChar& c : s) {
        const ushort u = c.unicode();
        if ((u >= 0xFF01 && u <= 0xFF5E) || u == 0x3000) {
            needs = true;
            break;
        }
    }
    if (!needs)
        return s;                     // 绝大多数查询就是纯 ASCII，别每个键都重搭一遍串
    QString out;
    out.reserve(s.size());
    for (const QChar& c : s) {
        const ushort u = c.unicode();
        if (u >= 0xFF01 && u <= 0xFF5E)
            out.append(QChar(u - 0xFEE0));
        else if (u == 0x3000)
            out.append(QLatin1Char(' '));
        else
            out.append(c);
    }
    return out;
}

// 一条应用的"使用次数"记在哪个键上。以前直接用 lnkPath，而**目录扫出来的那些没有 lnk**，
// 于是它们全共用同一个空键：这台机器实测那个键涨到 43，QQEX（没有快捷方式）就靠这 43 次
// "别人家的记录"排到了 QQ 前面。没有 lnk 就用 target 当键，各记各的。
QString usageKey(const QString& lnkPath, const QString& target)
{
    return lnkPath.isEmpty() ? target : lnkPath;
}

int scoreApp(const SysTools::Entry& a, const QString& low)
{
    if (SysTools::aliasMatches(a, low))
        return 0;
    const QString n = a.name.toLower();
    if (n.startsWith(low))
        return 0;
    const QStringList words = n.split(QRegularExpression("[\\s\\-_\\.]"), Qt::SkipEmptyParts);
    for (const QString& w : words)
        if (w.startsWith(low))
            return 1;
    // 拼音两档：renwu → 任务（全拼），rw → 任务/软件（首字母）。排在英文词首之后、
    // 子串之前 —— 打拼音的人要的就是那个中文名，比"名字里正好含这几个字母"更准。
    switch (Pinyin::match(a.name, low)) {
    case Pinyin::Full:
        return 2;
    case Pinyin::Initial:
        return 3;
    default:
        break;
    }
    if (n.contains(low))
        return 4;
    if (!a.target.isEmpty()
        && QFileInfo(a.target).fileName().toLower().contains(low))
        return 5;
    return -1;
}

} // namespace

SearchWindow::SearchWindow(QWidget* parent)
    : QWidget(parent)
{
    setWindowTitle(BuildChannel::displayName() + QStringLiteral(" 搜索"));
    buildUi();
    loadUsage();
    m_apps = SysTools::mergeApps(AppScanner::loadIndex());

    auto& index = FileIndexer::instance();
    connect(&index, &FileIndexer::indexingStarted, this, [this] {
        if (isVisible())
            setStatus(FileIndexer::instance().indexStatus());
    });
    connect(&index, &FileIndexer::indexingFinished, this, [this](int total) {
        if (!isVisible())
            return;
        setStatus(QStringLiteral("%1 · 应用 %2 · 索引条目 %3")
                      .arg(FileIndexer::instance().indexStatus()).arg(m_apps.size()).arg(total));
        if ((!m_fileQuery.isEmpty() || m_fileLimit) && halfWidth(m_input->text()).trimmed() == m_fileQuery) {
            if (m_fileLimit)
                m_fileLimit = kFilePageSize;
            ++m_searchSeq;
            startFileSearch(m_fileQuery);
        }
    });
}

void SearchWindow::buildUi()
{
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setMinimumSize(760, 420);
    m_skin = new LauncherSkin(this);
    m_skin->lower();

    m_input = new QLineEdit(this);
    m_input->setObjectName(QStringLiteral("input"));   // --pinyin 的端到端断言靠它找到输入框
    m_input->setFixedHeight(48);
    m_input->setPlaceholderText("搜索固定软件、应用、文件或网址");
    Theme::bindLauncher(m_input,
        "QLineEdit{background:transparent;border:none;color:@editText;"
        "font-size:15pt;padding:4px 10px;}");
    m_input->installEventFilter(this);

    // 右侧齿轮：打开配置页面
    m_settingsBtn = new GearButton(this);
    m_settingsBtn->setToolTip("设置");
    m_settingsBtn->setAccessibleName(QStringLiteral("设置"));
    m_settingsBtn->setFocusPolicy(Qt::StrongFocus);
    m_settingsBtn->setCursor(Qt::PointingHandCursor);
    m_settingsBtn->setObjectName(QStringLiteral("hotaruSettings"));
    m_settingsBtn->setFixedSize(28, 28);
    Theme::bindLauncher(m_settingsBtn,
        "QToolButton{background:transparent;border:1px solid transparent;border-radius:8px;}"
        "QToolButton:hover{background:@card;}QToolButton:focus{border-color:@accent;}");

    auto* inputRow = m_inputRow = new QWidget(this);
    inputRow->setStyleSheet("background:transparent;");
    auto* inputLay = new QHBoxLayout(inputRow);
    inputLay->setContentsMargins(0, 0, 0, 0);
    inputLay->setSpacing(2);
    m_clipHistoryBack = new QToolButton(inputRow);
    m_clipHistoryBack->setObjectName(QStringLiteral("clipHistoryBack"));
    m_clipHistoryBack->setText(QStringLiteral("返回"));
    m_clipHistoryBack->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_clipHistoryBack->setIcon(glyphIcon(ActionGlyph::Back));
    m_clipHistoryBack->setIconSize(QSize(17, 17));
    m_clipHistoryBack->setAccessibleName(QStringLiteral("返回剪贴板预览"));
    m_clipHistoryBack->setToolTip(QStringLiteral("返回剪贴板预览（Esc）"));
    m_clipHistoryBack->setFocusPolicy(Qt::StrongFocus);
    m_clipHistoryBack->setCursor(Qt::PointingHandCursor);
    Theme::bindLauncher(m_clipHistoryBack,
        "QToolButton{background:@card;border:1px solid transparent;border-radius:8px;"
        "color:@editText;padding:5px 10px;}"
        "QToolButton:hover{background:@rowSel;}QToolButton:focus{border-color:@accent;}");
    inputLay->addWidget(m_clipHistoryBack);
    m_clipHistoryBack->hide();
    connect(m_clipHistoryBack, &QToolButton::clicked, this, &SearchWindow::leaveClipboardHistory);
    inputLay->addWidget(m_input, 1);
    m_fileFilter = new QToolButton(inputRow);
    m_fileFilter->setObjectName(QStringLiteral("launcherFileFilter"));
    m_fileFilter->setText(QStringLiteral("筛选"));
    m_fileFilter->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_fileFilter->setIcon(glyphIcon(ActionGlyph::Filter));
    m_fileFilter->setIconSize(QSize(17, 17));
    m_fileFilter->setAccessibleName(QStringLiteral("筛选文件类型"));
    m_fileFilter->setToolTip(QStringLiteral("筛选文件类型"));
    m_fileFilter->setFocusPolicy(Qt::StrongFocus);
    m_fileFilter->setCursor(Qt::PointingHandCursor);
    Theme::bindLauncher(m_fileFilter,
        "QToolButton{background:@card;border:1px solid transparent;border-radius:8px;color:@editText;padding:5px 10px;}"
        "QToolButton:hover{background:@rowSel;}QToolButton:focus{border-color:@accent;}");
    inputLay->addWidget(m_fileFilter);
    connect(m_fileFilter, &QToolButton::clicked, this, &SearchWindow::showFileFilters);
    m_list = new QListWidget(this);
    m_list->setObjectName(QStringLiteral("list"));
    auto* results = new ResultDelegate(this, m_list);
    m_list->setItemDelegate(results);
    connect(m_list->verticalScrollBar(), &QScrollBar::valueChanged, results, [results] {
        results->setActionHover();
    });
    m_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setMouseTracking(true);
    m_list->viewport()->setMouseTracking(true);
    m_list->viewport()->installEventFilter(this);
    m_list->setVisible(false);
    Theme::bindLauncher(m_list,
        "QListWidget{background:transparent;border:none;outline:none;font-size:10.5pt;}"
        "QListWidget::item{background:transparent;}"
        "QScrollBar:vertical{background:transparent;width:6px;margin:2px;}"
        "QScrollBar::handle:vertical{background:@scrollHandle;border-radius:3px;min-height:20px;}"
        "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"
        "QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical{background:transparent;}");

    m_grid = new LauncherGrid(this);
    m_grid->installEventFilter(this);
    m_homePage = m_grid;
    connect(m_grid,&LauncherGrid::addRequested,this,[this](int row,int column,bool folder) {
        addPinnedFileOrFolder({},row,column,folder);
    });
    connect(m_grid,&LauncherGrid::createGroupRequested,this,
            &SearchWindow::createPanelGroup);
    connect(m_grid,&LauncherGrid::itemMenuRequested,this,&SearchWindow::pinnedMenu);
    wireGrid(m_grid);
    m_homeScroll = new QScrollArea(this);
    m_homeScroll->setObjectName(QStringLiteral("hotaruHomeScroll"));
    m_homeScroll->setWidgetResizable(true);
    m_homeScroll->setFrameShape(QFrame::NoFrame);
    m_homeScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_homeScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_homeScroll->setWidget(m_homePage);
    Theme::bindLauncher(m_homeScroll,
        "QScrollArea{background:transparent;border:none;}"
        "QScrollBar:vertical{background:transparent;width:7px;margin:2px;}"
        "QScrollBar::handle:vertical{background:@scrollHandle;border-radius:3px;min-height:24px;}"
        "QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"
        "QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical{background:transparent;}");
    m_homeScroll->setVisible(false);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QListWidget::customContextMenuRequested, this,
            [this](const QPoint& pos) { openContextMenu(m_list->mapToGlobal(pos)); });
    connect(m_list, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem*) { activateCurrent(); });

    m_hint = new QLabel(
        "右键管理 · 搜索启动", this);
    m_hint->setObjectName(QStringLiteral("launcherStatus"));
    m_hint->setTextFormat(Qt::PlainText);
    m_hint->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_hint->setFixedHeight(28);
    Theme::bindLauncher(m_hint, "color:@sectionText;background:transparent;font-size:7.5pt;");
    auto* pages=new PageBar(this);m_pageBar=pages;
    pages->request=[this](int page,bool empty) {
        if (empty) {
            QString error;
            if (!PinnedApps::addPage(&error)) {QMessageBox::warning(this,QStringLiteral("新建页面失败"),error);return;}
            rebuildHome();
        }
        m_grid->setPage(page);
    };
    pages->removePage=[this]{deleteCurrentPage();};
    connect(m_grid,&LauncherGrid::pageChanged,this,[this,pages](int page,int count) {
        pages->page=page;pages->count=count;pages->update();
        if (m_restoringPage || m_grid->isDragging()) return;
        auto cfg=PinnedApps::config();
        const int saved=qMin(page,PinnedApps::pageCount(cfg)-1);
        if (cfg.lastPage==saved) return;
        cfg.lastPage=saved;QString error;
        if (!PinnedApps::saveConfig(cfg,&error)) setStatus(QStringLiteral("页码未保存：")+error);
    });

    resize(kWindowWidth, 640);
    refreshSkin();

    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(120);
    connect(m_debounce, &QTimer::timeout, this, &SearchWindow::runSearch);
    connect(m_input, &QLineEdit::textChanged, this, [this](const QString&) {
        if (!m_clipHistoryAlias.isEmpty()) m_clipHistoryLimit = 30;
        scheduleSearch();
    });
    connect(m_settingsBtn, &QToolButton::clicked, this, &SearchWindow::openSettings);
    HotaruNativeHost::subscribeChanged(this, [this,
        files = HotaruNativeHost::enabled(QLatin1String(kHotaruLanFilesId)),
        alias = HotaruNativeHost::clipboardSearchAlias(), filePeers = QStringList{}, clipOnline = false]() mutable {
        const auto newFiles = HotaruNativeHost::enabled(QLatin1String(kHotaruLanFilesId));
        const auto newAlias = HotaruNativeHost::clipboardSearchAlias();
        const bool newClipOnline = !newAlias.isEmpty() && !HotaruNativeHost::peers(kHotaruFeatureClipboard).isEmpty();
        const auto query = halfWidth(m_input->text()).trimmed().toLower();
        QStringList peers;
        if (newFiles)
            for (const auto& item : HotaruNativeHost::peers(kHotaruFeatureFiles))
                peers << QString::fromLatin1(item.id.toHex()) << item.name << item.address;
        const bool refresh = (query.startsWith(QLatin1Char('@')) && (files != newFiles || peers != filePeers)) ||
            ((!m_clipHistoryAlias.isEmpty() || (!query.isEmpty() && (query == alias || query == newAlias))) && (alias != newAlias || clipOnline != newClipOnline));
        files = newFiles;
        alias = newAlias;
        clipOnline = newClipOnline;
        filePeers = std::move(peers);
        if (refresh && isVisible())
            runSearch();
    });
    connect(&ClipboardStore::instance(), &ClipboardStore::changed, this, [this] {
        const auto alias = HotaruNativeHost::clipboardSearchAlias();
        if (isVisible() && !alias.isEmpty() &&
            (!m_clipHistoryAlias.isEmpty() || halfWidth(m_input->text()).trimmed().compare(alias, Qt::CaseInsensitive) == 0))
            runSearch();
    });
    PluginHost::subscribeShortcutsChanged(this, [this] { if (isVisible()) runSearch(); });
    qApp->installEventFilter(this);

    // 装了新软件搜不到：应用索引以前只在启动时扫一次，配置里那个"扫描间隔"也没人读。
    m_appRescan = new QTimer(this);
    m_appRescan->setSingleShot(true);
    m_appRescan->setInterval(4000);
    m_lastAutoScan.start();
    connect(m_appRescan, &QTimer::timeout, this, [this] {
        const qint64 since = m_lastAutoScan.elapsed();
        if (since < 60 * 1000) {
            // 节流只能延后、不能丢弃：丢掉的话"装完软件"这次变更就永远没人处理了
            m_appRescan->start(60 * 1000 - since + 500);
            return;
        }
        m_lastAutoScan.restart();
        startScan(true, false);
    });
    // F1 浮层抢走激活时搜索框要先站着别走：窗口一 hide，浮层的"窗口吸附"
    // 就找不到搜索框了（截图像素里有它、可鼠标就是吸不上去）。浮层一关就补收。
    m_captureHold = new QTimer(this);
    m_captureHold->setInterval(200);
    connect(m_captureHold, &QTimer::timeout, this, [this] {
        if (CaptureState::isActive())
            return;
        m_captureHold->stop();
        if (!isActiveWindow() && (!m_menu || !m_menu->isVisible()))
            hide();
    });


}

// 监视快捷方式所在的目录（含子目录，深度与 AppScanner::scan 一致）。
// QFileSystemWatcher 不递归，所以开始菜单那两层树要逐个目录挂上去。
void SearchWindow::watchAppDirs()
{
    if (!m_appWatch) {
        m_appWatch = new QFileSystemWatcher(this);
        connect(m_appWatch, &QFileSystemWatcher::directoryChanged, this,
                [this](const QString& path) {
                    // 目录被删除重建后 Qt 会丢掉监视，补挂一次再防抖重扫
                    if (QDir(path).exists() && !m_appWatch->directories().contains(path))
                        m_appWatch->addPath(path);
                    m_appRescan->start();   // 变更成串到来时把重扫窗口往后推
                });
    }

    QStringList want;
    const auto collect = [&want](auto&& self, const QString& dir, int depth) -> void {
        want << dir;
        if (depth <= 0)
            return;
        QDir d(dir);
        for (const QFileInfo& fi : d.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot))
            self(self, fi.absoluteFilePath(), depth - 1);
    };
    const QString desktop = Platform::knownDir(Platform::KnownDir::UserDesktop);
    const QString pubDesktop = Platform::knownDir(Platform::KnownDir::SharedDesktop);
    const QString userProgs = Platform::knownDir(Platform::KnownDir::UserApps);
    const QString commonProgs = Platform::knownDir(Platform::KnownDir::SystemApps);
    if (!desktop.isEmpty())
        collect(collect, desktop, 1);
    if (!pubDesktop.isEmpty())
        collect(collect, pubDesktop, 0);
    if (!userProgs.isEmpty())
        collect(collect, userProgs, 10);
    if (!commonProgs.isEmpty())
        collect(collect, commonProgs, 10);

    QStringList cur = m_appWatch->directories();
    QStringList toAdd;
    for (const QString& d : std::as_const(want))
        if (!cur.contains(d, Qt::CaseInsensitive))
            toAdd << d;
    QStringList gone;
    for (const QString& d : std::as_const(cur))
        if (!QDir(d).exists())
            gone << d;
    if (!gone.isEmpty())
        m_appWatch->removePaths(gone);
    if (!toAdd.isEmpty())
        m_appWatch->addPaths(toAdd);
    Utils::log(QString("apps: watching %1 shortcut dirs (%2 new)")
                   .arg(m_appWatch->directories().size()).arg(toAdd.size()));
}

void SearchWindow::openSettings()
{
    // 必须在隐藏启动器之前确定屏幕，不能沿用设置窗口上次所在的副屏。
    QScreen* target=QGuiApplication::screenAt(frameGeometry().center());
    if (!target) target=screen();
    if (!target) target=QGuiApplication::primaryScreen();
    const QRect available=target->availableGeometry();
    MONITORINFO monitor{};monitor.cbSize=sizeof(monitor);
    const bool haveNativeWork=GetMonitorInfo(MonitorFromWindow(reinterpret_cast<HWND>(winId()),MONITOR_DEFAULTTONEAREST),&monitor);
    Utils::log(QStringLiteral("settings: 入口触发 reuse=%1 screen=%2 available=%3,%4 %5x%6 launcher=%7,%8")
        .arg(bool(m_settingsDlg)).arg(target->name()).arg(available.x()).arg(available.y()).arg(available.width()).arg(available.height()).arg(x()).arg(y()));
    closeGroup();
    m_grid->cancelDrag();
    m_settingsOpen=true;
    hide();
    if (!m_settingsDlg) {
        auto* dlg=new SettingsDialog(nullptr);m_settingsDlg=dlg;
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        connect(dlg,&SettingsDialog::rescanRequested,this,&SearchWindow::rescan);
        connect(dlg, &SettingsDialog::searchPreferencesChanged, this, [this] {
            if (m_fileLimit) m_fileLimit = kFilePageSize;
            runSearch();
        });
        connect(dlg, &SettingsDialog::hotkeyChanged, this, [this, dlg](const QString& sequence) {
            setProperty(kSettingsHotkeyApplied, false);
            emit hotkeyChanged(sequence);
            dlg->setProperty(kSettingsHotkeyApplied, property(kSettingsHotkeyApplied));
        });
        connect(dlg,&SettingsDialog::hotkeyCaptureActive,this,&SearchWindow::hotkeyCaptureActive);
        connect(dlg,&QObject::destroyed,this,[this] {m_settingsOpen=false;if (!m_quitting) refreshLauncher();});
        dlg->openAt(2,1);
        Utils::log(QStringLiteral("settings: 已创建并加载配置页"));
    }
    auto* dlg=m_settingsDlg.data();
    dlg->setWindowState(Qt::WindowNoState);
    dlg->winId();
    if (dlg->windowHandle()) dlg->windowHandle()->setScreen(target);
    if (dlg->layout()) dlg->layout()->setSizeConstraint(QLayout::SetNoConstraint);
    dlg->setMinimumSize(0,0);
    const auto fit=[dlg,available,monitor,haveNativeWork] {
        // 顶层 QWidget::move 接受外框位置；不能再加客户区边距，否则会偏移甚至越界。
        const QSize frameExtra=dlg->frameGeometry().size()-dlg->size();
        const QSize limit=(available.size()-frameExtra).expandedTo(QSize(1,1));
        dlg->setMaximumSize(limit);dlg->resize(QSize(1140,790).boundedTo(limit));
        const QSize outer=dlg->frameGeometry().size();
        dlg->move(available.topLeft()+QPoint((available.width()-outer.width())/2,(available.height()-outer.height())/2));
        if (!dlg->isVisible() || !haveNativeWork || QGuiApplication::platformName()!=QStringLiteral("windows")) return;
        // Windows 缩放后的真实可见边框可能与 Qt frameGeometry 相差数像素。
        // 用 DWM 的物理像素外框校正尺寸和位置，系统阴影不计入可用尺寸。
        const HWND handle=reinterpret_cast<HWND>(dlg->winId());
        RECT visible{},native{};
        if (FAILED(DwmGetWindowAttribute(handle,DWMWA_EXTENDED_FRAME_BOUNDS,&visible,sizeof(visible)))) return;
        const int excessWidth=qMax(0,int(visible.right-visible.left-(monitor.rcWork.right-monitor.rcWork.left)));
        const int excessHeight=qMax(0,int(visible.bottom-visible.top-(monitor.rcWork.bottom-monitor.rcWork.top)));
        if (excessWidth || excessHeight) {
            const qreal dpr=dlg->devicePixelRatioF();
            const QSize correction(qCeil(excessWidth/dpr),qCeil(excessHeight/dpr));
            dlg->setMaximumSize((limit-correction).expandedTo(QSize(1,1)));
            dlg->resize((dlg->size()-correction).expandedTo(QSize(1,1)));
            DwmGetWindowAttribute(handle,DWMWA_EXTENDED_FRAME_BOUNDS,&visible,sizeof(visible));
        }
        if (!GetWindowRect(handle,&native)) return;
        const int left=monitor.rcWork.left+(monitor.rcWork.right-monitor.rcWork.left-(visible.right-visible.left))/2;
        const int top=monitor.rcWork.top+(monitor.rcWork.bottom-monitor.rcWork.top-(visible.bottom-visible.top))/2;
        SetWindowPos(handle,nullptr,left-(visible.left-native.left),top-(visible.top-native.top),0,0,SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
    };
    fit();
    dlg->showNormal();dlg->raise();dlg->activateWindow();
    fit();QTimer::singleShot(0,dlg,fit);
    HWND h=reinterpret_cast<HWND>(dlg->winId());
    ShowWindow(h,SW_RESTORE);SetForegroundWindow(h);
    // 记录 Qt 与原生矩形，便于区分命中失败、窗口隐藏和跨屏定位问题。
    QTimer::singleShot(100,dlg,[dlg] {
        RECT r{};const auto h=reinterpret_cast<HWND>(dlg->winId());GetWindowRect(h,&r);
        const auto frame=dlg->frameGeometry();
        Utils::log(QStringLiteral("settings: displayed visible=%1 active=%2 nativeVisible=%3 rect=%4,%5 %6x%7 qtFrame=%8,%9 %10x%11")
            .arg(dlg->isVisible()).arg(dlg->isActiveWindow()).arg(IsWindowVisible(h)).arg(r.left).arg(r.top).arg(r.right-r.left).arg(r.bottom-r.top)
            .arg(frame.x()).arg(frame.y()).arg(frame.width()).arg(frame.height()));
    });
}

void SearchWindow::requestQuit()
{
    if (m_quitting)
        return;
    const auto focusWindow = [](QWidget* widget) {
        if (widget->isMinimized()) widget->showNormal();
        widget->raise();
        widget->activateWindow();
    };
    if (m_quitPrompt) {
        focusWindow(m_quitPrompt);
        return;
    }
    if (m_settingsDlg) {
        if (auto* modal = QApplication::activeModalWidget()) {
            focusWindow(modal);
            if (!m_quitPending) {
                m_quitPending = true;
                auto* retry = new QTimer(this);
                retry->setInterval(100);
                connect(retry, &QTimer::timeout, this, [this, retry] {
                    if (QApplication::activeModalWidget()) return;
                    retry->stop();
                    retry->deleteLater();
                    m_quitPending = false;
                    requestQuit();
                });
                retry->start();
            }
            return;
        }
        focusWindow(m_settingsDlg);
        auto* prompt = new QMessageBox(QMessageBox::Question, QStringLiteral("退出 Hotaru"),
            QStringLiteral("是否退出 Hotaru？"),
            QMessageBox::NoButton, m_settingsDlg);
        m_quitPrompt = prompt;
        prompt->setAttribute(Qt::WA_DeleteOnClose);
        auto* quit = prompt->addButton(QStringLiteral("确认"), QMessageBox::AcceptRole);
        auto* cancel = prompt->addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        prompt->setDefaultButton(cancel);
        prompt->setEscapeButton(cancel);
        connect(prompt, &QMessageBox::finished, this, [this, prompt, quit] {
            m_quitPrompt.clear();
            if (prompt->clickedButton() != quit)
                return;
            m_quitting = true;
            QTimer::singleShot(0, this, [this] {
                delete m_settingsDlg.data();
                QCoreApplication::quit();
            });
        });
        prompt->open();
        return;
    }
    m_quitting = true;
    QCoreApplication::quit();
}

void SearchWindow::openSettingsPage(int menuRow)
{
    openSettings();
    if (auto* dlg = qobject_cast<SettingsDialog*>(m_settingsDlg.data()))
        dlg->openAt(menuRow);
}

void SearchWindow::openNativePlugin(const QString& id, const QByteArray& target)
{
    openSettings();
    if (auto* dialog = qobject_cast<SettingsDialog*>(m_settingsDlg.data()))
        dialog->openNativePlugin(id, target);
}

void SearchWindow::openTool(const QString& id, const QString& text)
{
    openSettings();
    if (auto* dlg = qobject_cast<SettingsDialog*>(m_settingsDlg.data()))
        dlg->showTool(id, text);
}

// ---------- 显示/隐藏 ----------

void SearchWindow::showLauncher(const char* why)
{
    // 设置页现在是非模态的，热键随时能把搜索框弹出来（以前模态时弹出来也打不了字）
    Utils::log(QStringLiteral("show: 呼出（要求者=%1）").arg(QString::fromUtf8(why)));
    m_hadForeground = false;   // 每一次呼出重新判：见 blurAction
    m_showLatency.start();
    m_paintLogged = false;
    const int wsBefore = Platform::workingSetMB();
    QElapsedTimer lap;
    lap.start();
    QScreen* s = QGuiApplication::screenAt(QCursor::pos());
    if (!s)
        s = QGuiApplication::primaryScreen();
    const QRect g = s->availableGeometry();
    move(g.center().x() - width() / 2, g.top() + int(g.height() * 0.20));
    m_clipHistoryAlias.clear();
    m_fileLimit = 0;
    m_fileViewRequested = false;
    m_selectedFileType.clear();
    m_returnToMore = false;
    m_input->setPlaceholderText(QStringLiteral("搜索固定软件、应用、文件或网址"));
    m_input->clear(); // 再次呼出不保留上一次的搜索
    runSearch();
    setStatus(FileIndexer::instance().indexStatus());
    const auto pageConfig=PinnedApps::config();
    m_grid->setPage(pageConfig.rememberPage?pageConfig.lastPage:0);
    const qint64 msLayout = lap.elapsed();
    lap.restart();
    // 被最小化过（或 Win+D 之后）单纯 show() 不会把它从最小化状态拉回来，
    // 表现同样是"按了热键没出来"，所以这里显式清掉最小化位
    setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    show();
    const qint64 msShow = lap.elapsed();
    raise();
    // 后台进程调用 SetForegroundWindow 会被 Windows 前台锁拦住，
    // 附加到当前前台线程的输入队列后再置前，保证弹出即可输入
    HWND h = reinterpret_cast<HWND>(winId());
    HWND fg = GetForegroundWindow();
    m_prevFg = reinterpret_cast<WId>(fg);   // Ctrl+Enter 粘贴要还给这个窗口
    DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD curThread = GetCurrentThreadId();
    const bool attached = fgThread && fgThread != curThread
                          && AttachThreadInput(curThread, fgThread, TRUE);
    SetForegroundWindow(h);
    activateWindow();
    if (attached)
        AttachThreadInput(curThread, fgThread, FALSE);
    // 只在没抢到前台时留痕：那时窗口是"已显示但在别的窗口后面"，
    // 用户视角就是"按了热键没出来"，日志里必须能看出来是这一步而不是热键没到
    if (GetForegroundWindow() != h)
        Utils::log(QString("show: 置前失败（SetForegroundWindow 没抢到，前台仍是 0x1）")
                       .arg(quintptr(GetForegroundWindow()), 0, 16));
    m_input->setFocus();
    const qint64 msFg = lap.elapsed();
    lap.restart();
    m_showTime.start();
    runSearch();
    // 只在真的慢下来时才留痕（正常是 2-3ms，每次按热键都写一行会把日志刷满）
    if (m_showLatency.elapsed() > 30)
        Utils::log(QString("show: 慢启动器 布局=%1 建窗口=%2 置前=%3 结果=%4 合计=%5ms 工作集 %6→%7MB")
                       .arg(msLayout).arg(msShow).arg(msFg).arg(lap.elapsed()).arg(m_showLatency.elapsed())
                       .arg(wsBefore).arg(Platform::workingSetMB()));
}

void SearchWindow::warmUp()
{
    ensurePolished();
}

void SearchWindow::toggleVisible()
{
    // 以前这里只看 isVisible()，会出"有时候按了没反应"：这个窗口失焦不自动收起，
    // 于是它完全可能正躲在别的窗口后面（用户看不见）。那种状态下再按热键，
    // 旧逻辑走的是 hide() —— 按一下没出来，得再按一遍才出来。
    // 正确的判据是"它就是当前前台窗口"才收起，否则一律呼出并置前。
    // 注意最小化那一支：实测窗口被最小化之后 GetForegroundWindow() 仍然算它自己，
    // 所以"在前台"必须同时要求"没被最小化"，否则按热键会变成把它 hide 掉（--toggle 抓到过）。
    const bool visible = isVisible();
    const bool minimized = (windowState() & Qt::WindowMinimized) != 0;
    const bool fgIsMine = GetForegroundWindow() == reinterpret_cast<HWND>(winId());
    const bool onTop = visible && !minimized && fgIsMine;
    Utils::log(QStringLiteral("hotkey: %1（visible=%2 最小化=%3 前台=%4 位置=%5,%6 %7x%8 屏幕=%9 距上次呼出=%10ms）")
                   .arg(onTop ? QStringLiteral("收起") : QStringLiteral("呼出"))
                   .arg(visible ? 1 : 0).arg(minimized ? 1 : 0).arg(fgIsMine ? 1 : 0)
                   .arg(x()).arg(y()).arg(width()).arg(height())
                   .arg(QGuiApplication::screenAt(geometry().center()) ? QStringLiteral("有")
                                                                       : QStringLiteral("无"))
                   // 这一列是用来判"两次按压被吞"的：间隔只有两三百毫秒的一对，
                   // 说明第一次还堵在消息队列里，第二次落地就成了 show 完立刻 hide（=用户看到"没出来"）
                   .arg(m_showTime.isValid() ? m_showTime.elapsed() : -1));
    if (onTop)
        hide();
    else
        showLauncher("热键");
}

void SearchWindow::updateHeight()
{
    const QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    const bool searchOnly = !cfg.value("ui/favoritesOnEmpty", true).toBool();
    if (searchOnly && !m_searchOnly) m_gridWindowSize = size();
    const bool restoreGrid = m_searchOnly && !searchOnly;
    m_searchOnly = searchOnly;
    m_skin->setCompact(searchOnly, !m_list->isHidden() && m_list->count()>0);
    m_skin->setSurfaceVisible(true);
    m_hint->setVisible(!searchOnly);
    if (searchOnly) {
        // 收起固定面板时保留主题搜索外框，结果仍按实际行高展开。
        int resultHeight = 0;
        if (!m_list->isHidden())
            for (int row = 0; row < qMin(m_list->count(), kMaxVisibleRows); ++row)
                resultHeight += m_list->sizeHintForRow(row);
        const bool skinned = m_skin->active();
        const int chrome = skinned ? m_skin->compactHeight(1)-1 : 82;
        if (const auto* targetScreen = screen())
            resultHeight = qMin(resultHeight, qMax(kRowHeight,
                targetScreen->availableGeometry().bottom() - frameGeometry().top() + 1 - chrome));
        setMinimumSize(skinned ? qMax(760,m_gridMinimumSize.width()) : 760, 72);
        setFixedHeight(skinned ? m_skin->compactHeight(resultHeight)
                              : resultHeight > 0 ? 82 + resultHeight : 72);
    } else {
        setMaximumHeight(QWIDGETSIZE_MAX);
        setMinimumSize(m_gridMinimumSize);
        if (restoreGrid) resize(QSize(width(), m_gridWindowSize.height()).expandedTo(m_gridMinimumSize));
    }
    layoutLauncher();
    update();
}

void SearchWindow::layoutLauncher()
{
    if (!m_inputRow || !m_hint || !m_homeScroll) return;
    m_skin->setGeometry(rect());
    const bool skinned = m_skin->active();
    if (m_searchOnly) {
        if (skinned) {
            const QRect search = m_skin->compactSearchRect();
            m_inputRow->setGeometry(search.adjusted(0,0,-44,0));
            QRect content = m_skin->compactContentRect();
            const auto& surface = Theme::currentPackage().surface;
            content.setHeight(qMax(0,height()-surface.framePadding.bottom()-surface.frameMargins.bottom()-8-content.y()));
            m_list->setGeometry(content);
            m_settingsBtn->setGeometry(search.right()-27,search.center().y()-13,28,28);
        } else {
            m_inputRow->setGeometry(14, 12, width()-72, 48);
            m_list->setGeometry(14, 70, width()-28, qMax(0,height()-82));
            m_settingsBtn->setGeometry(width()-44, 22, 28, 28);
        }
        m_settingsBtn->raise();
        m_skin->lower();
        return;
    }
    const QRect search = skinned ? m_skin->searchRect() : QRect(14, 12, width()-28, 48);
    const QRect content = skinned ? m_skin->contentRect() : QRect(14, 70, width()-28, height()-110);
    m_inputRow->setGeometry(search);
    m_homeScroll->setGeometry(content);
    m_list->setGeometry(content);
    const QRect footer=skinned ? m_skin->footerRect() : QRect(22,height()-34,width()-44,28);
    const QRect themedSettings=skinned ? m_skin->settingsRect() : QRect(footer.right()-27,footer.y(),28,28);
    const QRect settings(themedSettings.center().x()-13,footer.bottom()-27,28,28);
    const int pageX=qBound(footer.x(),footer.center().x()-72,settings.left()-148);
    if (m_pageBar) {m_pageBar->setGeometry(pageX,settings.y(),144,28);m_pageBar->raise();}
    m_hint->setGeometry(footer.x(),settings.y(),qMax(0,pageX-footer.x()-8),28);
    m_settingsBtn->setGeometry(settings);
    m_settingsBtn->raise();m_hint->raise();
    if (m_groupPanel && m_groupPanel->isVisible()) {
        const QSize size=QSize(520,440).boundedTo(content.size());
        m_groupPanel->setGeometry(QRect(content.center()-QPoint(size.width()/2,size.height()/2),size));
        m_groupPanel->raise();
    }
    setStatus(m_hint->toolTip().isEmpty()?QStringLiteral("右键管理 · 搜索启动"):m_hint->toolTip());
    m_skin->lower();
}

void SearchWindow::refreshSkin()
{
    if (!m_skin) return;
    Theme::applyToLauncher(this);
    m_skin->reload();
    if (m_skin->active()) {
        const auto& surface = Theme::currentPackage().surface;
        m_gridMinimumSize = QSize(qMax(760, surface.frameMargins.left()+surface.frameMargins.right()+400),
                       qMax(420, surface.frameMargins.top()+surface.frameMargins.bottom()+surface.framePadding.top()+220));
        if (Theme::currentPackage().schemaVersion>=2) m_gridMinimumSize = surface.canvasSize;
    } else m_gridMinimumSize = QSize(760,420);
    updateHeight();
}

void SearchWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    layoutLauncher();
}

void SearchWindow::addPinnedFileOrFolder(const QString& id,int row,int column,bool folder)
{
    if (!id.isEmpty()) for (const auto& app:PinnedApps::load()) if (app.id==id) folder=PinnedApps::targetType(app)=="folder";
    const QString path=folder?QFileDialog::getExistingDirectory(this,QStringLiteral("选择磁盘文件夹"))
        :QFileDialog::getOpenFileName(this,QStringLiteral("选择程序或脚本"),{},QStringLiteral("程序与脚本 (*.exe *.lnk *.bat *.cmd)"));
    if (path.isEmpty()) return;
    QString error;
    if (id.isEmpty()) {
        if (!PinnedApps::add(PinnedApps::fromTarget(path),row,column,&error)) QMessageBox::warning(this,QStringLiteral("无法固定"),error);
    } else {
        auto cfg=PinnedApps::config();
        for (auto& app:cfg.pinnedApps) if (app.id==id) {
            const auto target=PinnedApps::fromTarget(path);app.targetPath=target.targetPath;app.targetType=target.targetType;
            app.iconPath.clear();app.workingDirectory=target.workingDirectory;
        }
        if (!PinnedApps::saveConfig(cfg,&error)) QMessageBox::warning(this,QStringLiteral("保存失败"),error);
    }
    runSearch();
}

void SearchWindow::createPanelGroup(int row, int column)
{
    if (m_groupPanel && m_groupPanel->isVisible())
        return;
    QString title;
    if (!promptRename(QStringLiteral("新建文件夹"), true, &title))
        return;
    QString error;
    if (!PinnedApps::createGroup(title, row, column, &error)) {
        QMessageBox::warning(this, QStringLiteral("无法新建面板文件夹"), error);
        return;
    }
    refreshLauncher();
}

void SearchWindow::addToGroup(int row, int column, bool folder)
{
    if (m_openGroup.isEmpty())
        return;
    const QString path = folder
        ? QFileDialog::getExistingDirectory(this, QStringLiteral("选择磁盘文件夹"))
        : QFileDialog::getOpenFileName(this, QStringLiteral("选择程序或脚本"), {},
                                       QStringLiteral("程序与脚本 (*.exe *.lnk *.bat *.cmd)"));
    if (path.isEmpty())
        return;
    auto item = PinnedApps::fromTarget(path);
    item.groupId = m_openGroup;
    QString error;
    if (!PinnedApps::add(item, row, column, &error))
        QMessageBox::warning(this, QStringLiteral("无法固定"), error);
    refreshLauncher();
}

void SearchWindow::wireGrid(LauncherGrid* grid)
{
    connect(grid,&LauncherGrid::activated,this,&SearchWindow::activatePinned);
    connect(grid,&LauncherGrid::renameRequested,this,&SearchWindow::renamePinned);
    connect(grid,&LauncherGrid::deletePageRequested,this,&SearchWindow::deleteCurrentPage);
    connect(grid,&LauncherGrid::moveRequested,this,[this,grid](const QString& id,int row,int column){applyGridDrop(grid,id,row,column);});
    connect(grid,&LauncherGrid::mergeRequested,this,[this,grid](const QString& id,const QString& target){applyGridDrop(grid,id,0,0,target);});
    if (grid==m_grid) {
        connect(grid,&LauncherGrid::dragCanceled,this,[this] {
            if (m_transferGroup.isEmpty()) return;
            const auto origin=m_transferGroup;const int page=m_transferPage,home=m_transferHomePage;
            m_transferGroup.clear();m_restoringPage=true;m_grid->setPage(home);m_restoringPage=false;
            openGroup(origin,page);
        });
    }
}

void SearchWindow::activatePinned(const QString& id)
{
    const auto cfg=PinnedApps::config();
    for (const auto& g:cfg.groups) if (g.id==id) {openGroup(id);return;}
    for (const auto& app:cfg.pinnedApps) if (app.id==id) {
        QString error;
        if (!PinnedApps::launch(app,&error)) QMessageBox::warning(this,QStringLiteral("启动失败"),error+QStringLiteral("\n右键图标可以重新定位程序。"));
        else hide();
        return;
    }
}

void SearchWindow::applyGridDrop(LauncherGrid* grid,const QString& id,int row,int column,const QString& mergeTarget)
{
    const auto before=PinnedApps::config();
    const QString scope=grid==m_groupGrid?m_openGroup:QString();
    const QString transfer=m_transferGroup;
    const int originalHome=transfer.isEmpty()?m_grid->currentPage():m_transferHomePage;
    int originalPage=0;
    for (const auto& a:before.pinnedApps) if (a.id==id) originalPage=a.gridRow/(a.groupId.isEmpty()?before.gridRows:3);
    for (const auto& g:before.groups) if (g.id==id) originalPage=g.gridRow/before.gridRows;
    const int destination=grid->currentPage();
    QString error;
    const bool ok=mergeTarget.isEmpty()?PinnedApps::moveTo(id,scope,row,column,&error):PinnedApps::merge(id,mergeTarget,&error);
    m_transferGroup.clear();
    if (!ok) {
        closeGroup();rebuildHome();
        m_restoringPage=true;m_grid->setPage(transfer.isEmpty() && scope.isEmpty()?originalPage:originalHome);m_restoringPage=false;
        if (!scope.isEmpty()) openGroup(scope,originalPage);
        else if (!transfer.isEmpty()) openGroup(transfer,m_transferPage);
        QMessageBox::warning(this,QStringLiteral("布局未保存"),error);
        return;
    }
    if (mergeTarget.isEmpty() && transfer.isEmpty()) {
        // 同一容器的移动保留正在播放的吸附动画；分组封面在关闭二级页时刷新。
        if (!scope.isEmpty()) m_groupPanel->setProperty("refreshCover",true);
        return;
    }
    // 提交后重建全部布局，才能同时更新分组封面、隐藏占位和空分组清理。
    rebuildHome();
    if (scope.isEmpty()) m_grid->setPage(destination);
    else if (m_groupGrid && !m_openGroup.isEmpty()) m_groupGrid->setPage(destination);
}

void SearchWindow::renamePinned(const QString& id)
{
    renamePinnedInteractive(id);
}

bool SearchWindow::renamePinnedInteractive(const QString& id)
{
    const auto cfg=PinnedApps::config();QString title;
    bool isGroup=false;
    for (const auto& a:cfg.pinnedApps) if (a.id==id) title=a.title;
    for (const auto& g:cfg.groups) if (g.id==id) { title=g.title; isGroup=true; }
    QString name;
    if (!promptRename(title, isGroup, &name))
        return false;
    QString error;
    if (!PinnedApps::rename(id,name,&error)) {
        QMessageBox::warning(this,QStringLiteral("重命名失败"),error);
        return false;
    }
    refreshLauncher();
    return true;
}

bool SearchWindow::promptRename(const QString& initial, bool isGroup, QString* result)
{
    if (!result)
        return false;
    QDialog dialog(this);
    dialog.setWindowTitle(isGroup ? QStringLiteral("重命名面板文件夹") : QStringLiteral("重命名固定项"));
    dialog.setMinimumWidth(500);
    dialog.setObjectName(QStringLiteral("renameDialog"));
    auto* layout=new QVBoxLayout(&dialog);
    layout->setContentsMargins(22,20,22,18);
    auto* hint=new QLabel(QStringLiteral("只修改面板显示名，不修改源文件或磁盘目录。"),&dialog);
    hint->setObjectName(QStringLiteral("modalHint"));hint->setWordWrap(true);layout->addWidget(hint);
    auto* edit=new QLineEdit(initial,&dialog);edit->setObjectName(QStringLiteral("renameEdit"));edit->setMinimumHeight(44);edit->selectAll();layout->addWidget(edit);
    auto* errorHint=new QLabel(&dialog);errorHint->setObjectName(QStringLiteral("modalError"));layout->addWidget(errorHint);
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);layout->addWidget(buttons);
    auto* ok=buttons->button(QDialogButtonBox::Ok);
    ok->setObjectName(QStringLiteral("primary"));
    ok->setText(QStringLiteral("确定"));
    auto* cancelButton = buttons->button(QDialogButtonBox::Cancel);
    cancelButton->setObjectName(QStringLiteral("secondary"));
    cancelButton->setText(QStringLiteral("取消"));
    ok->setMinimumWidth(88); cancelButton->setMinimumWidth(88);
    auto validate=[edit,errorHint,ok]{const bool good=!edit->text().trimmed().isEmpty();ok->setEnabled(good);errorHint->setText(good?QString():QStringLiteral("名称不能为空。"));};
    connect(edit,&QLineEdit::textChanged,&dialog,validate);
    connect(edit,&QLineEdit::returnPressed,&dialog,[&dialog,ok]{if(ok->isEnabled()) dialog.accept();});
    connect(buttons,&QDialogButtonBox::accepted,&dialog,[&dialog,ok]{if(ok->isEnabled()) dialog.accept();});
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    validate();
    Theme::bindModal(&dialog);
    if (dialog.exec()!=QDialog::Accepted) return false;
    *result = edit->text().trimmed();
    return true;
}

void SearchWindow::deleteCurrentPage()
{
    const auto cfg=PinnedApps::config();const int page=m_grid->currentPage();
    if (PinnedApps::pageCount(cfg)<=1) return;
    bool migrate=false;
    if (PinnedApps::pageOccupied(cfg,page)) {
        const auto choice=QMessageBox::question(this,QStringLiteral("删除当前页"),QStringLiteral("是否迁移图标后删除？\n选择“否”将仅移除此页的固定配置，不删除源文件。"),QMessageBox::Yes|QMessageBox::No|QMessageBox::Cancel,QMessageBox::Yes);
        if (choice==QMessageBox::Cancel) return;
        migrate=choice==QMessageBox::Yes;
    }
    QString error;
    if (!PinnedApps::deletePage(page,migrate,&error)) {
        // 写入失败直接报错，不能再次选择删除而覆盖失败前的状态。
        if (migrate && error==QStringLiteral("其他现有页面的空格不足")) {
            if (QMessageBox::question(this,QStringLiteral("迁移失败"),QStringLiteral("迁移失败，是否保留此页？\n")+error,QMessageBox::Yes|QMessageBox::No,QMessageBox::Yes)==QMessageBox::Yes) return;
            if (!PinnedApps::deletePage(page,false,&error)) {QMessageBox::warning(this,QStringLiteral("删除失败"),error);return;}
        } else {QMessageBox::warning(this,QStringLiteral("删除失败"),error);return;}
    }
    rebuildHome();m_grid->setPage(qMin(page,PinnedApps::pageCount(PinnedApps::config())-1));
}

void SearchWindow::closeGroup()
{
    m_openGroup.clear();
    if (m_groupGrid) m_groupGrid->cancelDrag();
    if (m_groupPanel) m_groupPanel->hide();
    if (m_groupPanel && m_groupPanel->property("refreshCover").toBool()) {
        m_groupPanel->setProperty("refreshCover",false);rebuildHome();
    }
}

void SearchWindow::openGroup(const QString& id,int page)
{
    const auto cfg=PinnedApps::config();
    const auto found=std::find_if(cfg.groups.cbegin(),cfg.groups.cend(),[&](const auto& g){return g.id==id;});
    if (found==cfg.groups.cend()) {closeGroup();return;}
    if (!m_groupPanel) {
        auto* panel=new QFrame(this);m_groupPanel=panel;panel->setObjectName("hotaruGroupPanel");
        Theme::bindLauncher(panel,"QFrame#hotaruGroupPanel{background:@window;border:1px solid @borderHi;border-radius:16px;}");
        auto* layout=new QVBoxLayout(panel);layout->setContentsMargins(18,12,18,6);
        m_groupTitle=new QLabel(panel);m_groupTitle->setAlignment(Qt::AlignCenter);
        Theme::bindLauncher(m_groupTitle,"color:@text;background:transparent;font-size:13pt;font-weight:600;border:none;");
        layout->addWidget(m_groupTitle);
        m_groupGrid=new LauncherGrid(panel);m_groupGrid->setObjectName("hotaruGroupGrid");m_groupGrid->setGroupMode(true);
        layout->addWidget(m_groupGrid,1);wireGrid(m_groupGrid);
        connect(m_groupGrid,&LauncherGrid::itemMenuRequested,this,&SearchWindow::pinnedMenu);
        connect(m_groupGrid,&LauncherGrid::transferRequested,this,[this](const QString& itemId,const QPoint& global) {
            const auto cfg=PinnedApps::config();
            for (const auto& app:cfg.pinnedApps) if (app.id==itemId) {
                m_transferGroup=app.groupId;m_transferPage=m_groupGrid->currentPage();m_transferHomePage=m_grid->currentPage();
                closeGroup();
                m_grid->beginExternalDrag({app,letterIcon(app.title,Theme::launcherColor("accent")),PinnedApps::targetExists(app)},global);
                return;
            }
        });
        connect(m_groupGrid, &LauncherGrid::addRequested, this,
                [this](int row, int col, bool folder) { addToGroup(row, col, folder); });
        auto* pages=new PageBar(panel);pages->setFixedSize(144,24);layout->addWidget(pages,0,Qt::AlignHCenter);
        pages->request=[this](int page,bool extra){m_groupGrid->setPage(page,extra);};
        connect(m_groupGrid,&LauncherGrid::pageChanged,pages,[pages](int page,int count){pages->page=page;pages->count=count;pages->update();});
    }
    m_openGroup=id;m_groupTitle->setText(found->title);
    QVector<LauncherGrid::Item> items;
    for (const auto& app:cfg.pinnedApps) if (app.groupId==id)
        items.append({app,letterIcon(app.title,Theme::launcherColor("accent")),PinnedApps::targetExists(app)});
    m_groupGrid->setItems(items,3,3);m_groupGrid->setPage(page);
    const QRect content=m_homeScroll->geometry();
    const QSize size=QSize(520,440).boundedTo(content.size());
    m_groupPanel->setGeometry(QRect(content.center()-QPoint(size.width()/2,size.height()/2),size));
    m_groupPanel->show();m_groupPanel->raise();m_groupGrid->setFocus();
}

void SearchWindow::pinnedMenu(const QString& id,const QPoint& globalPos)
{
    const auto cfg=PinnedApps::config();
    const auto group=std::find_if(cfg.groups.cbegin(),cfg.groups.cend(),[&](const auto& g){return g.id==id;});
    if (group!=cfg.groups.cend()) {
        QMenu menu(this);Theme::bindLauncherMenu(&menu);m_menu=&menu;
        menu.addAction(QStringLiteral("打开"),this,[this,id]{openGroup(id);});
        menu.addAction(QStringLiteral("重命名…"),this,[this,id]{renamePinned(id);});
        menu.addAction(QStringLiteral("解散"),this,[this,id] {
            QString error;if (!PinnedApps::dissolve(id,&error)) QMessageBox::warning(this,QStringLiteral("无法解散"),error);
            refreshLauncher();
        });
        menu.exec(globalPos);m_menu=nullptr;return;
    }
    const auto apps=cfg.pinnedApps;
    const auto found=std::find_if(apps.cbegin(),apps.cend(),[&](const auto& a){return a.id==id;});
    if (found==apps.cend()) return;
    const auto app=*found;
    QMenu menu(this);Theme::bindLauncherMenu(&menu);m_menu=&menu;
    const auto invoke=[this,app](bool admin) {
        QString error;
        const bool ok=admin?PinnedApps::launchAdmin(app,&error):PinnedApps::launch(app,&error);
        if (!ok) QMessageBox::warning(this,QStringLiteral("启动失败"),error);
        else hide();
    };
    menu.addAction(QStringLiteral("运行"),this,[invoke]{invoke(false);})->setEnabled(PinnedApps::targetExists(app));
    if (PinnedApps::canRunAdmin(app))
        menu.addAction(app.targetPath == QLatin1String("system:hosts") ? QStringLiteral("以管理员身份编辑 Hosts")
            : QStringLiteral("以管理员身份运行"),this,[invoke]{invoke(true);});
    if (const auto label = PinnedApps::revealLabel(app); !label.isEmpty())
        menu.addAction(glyphIcon(ActionGlyph::Locate), label, this, [app]{PinnedApps::reveal(app);});
    menu.addSeparator();
    menu.addAction(QStringLiteral("重命名…"),this,[this,id]{renamePinned(id);});
    menu.addAction(QStringLiteral("属性…"),this,[this,id]{if (PinnedApps::editProperties(id,this)) runSearch();});
    if (!PinnedApps::isSystemTarget(app) && !PinnedApps::targetExists(app))
        menu.addAction(QStringLiteral("重新定位…"),this,[this,id]{addPinnedFileOrFolder(id);});
    menu.addAction(QStringLiteral("移除"),this,[this,id] {
        QString error;if (!PinnedApps::remove(id,&error)) QMessageBox::warning(this,QStringLiteral("移除失败"),error);
        runSearch();
    });
    menu.exec(globalPos);m_menu=nullptr;
}

PinnedApp SearchWindow::resultPinnedApp(const SearchResult& r) const
{
    if (r.kind==SearchResult::PinnedApp) for (const auto& app:PinnedApps::load()) if (app.id==r.target) return app;
    const auto target = !r.systemId.isEmpty() ? QStringLiteral("system:") + r.systemId
        : r.kind == SearchResult::App && !r.extra.isEmpty() ? r.extra : r.target;
    auto app = PinnedApps::fromTarget(target);
    if (!r.appIconPath.isEmpty() && PinnedApps::isSystemTarget(app)) app.iconPath = r.appIconPath;
    app.title=r.title;return app;
}
bool SearchWindow::canPinResult(const SearchResult& r) const
{
    return (r.kind==SearchResult::App || r.kind==SearchResult::File || r.kind==SearchResult::PinnedApp)
        && PinnedApps::supportsTarget(resultPinnedApp(r).targetPath);
}
void SearchWindow::resultAction(int index,bool pin)
{
    if (index<0 || index>=m_results.size()) return;
    const auto result=m_results[index];const auto app=resultPinnedApp(result);
    if (pin) {
        if (!canPinResult(result) || PinnedApps::isPinned(app)) return;
        QString error;
        if (!PinnedApps::add(app,-1,-1,&error)) QMessageBox::warning(this,QStringLiteral("固定失败"),error);
        m_list->viewport()->update();
    } else {
        if (PinnedApps::isSystemTarget(app)) {
            PinnedApps::reveal(app);
            return;
        }
        QString path=PinnedApps::revealTarget(app);
        if (result.kind==SearchResult::App && QFileInfo::exists(result.target)) path=result.target;
        Platform::reveal(path);
    }
}

void SearchWindow::rebuildHome()
{
    const auto cfg = PinnedApps::config();
    QVector<LauncherGrid::Item> items;
    for (auto app : cfg.pinnedApps) {
        if (!app.groupId.isEmpty()) continue;
        items << LauncherGrid::Item{app,letterIcon(app.title,Theme::launcherColor("accent")),PinnedApps::targetExists(app)};
    }
    for (const auto& g:cfg.groups) {
        PinnedApp app;app.id=g.id;app.title=g.title;app.gridRow=g.gridRow;app.gridColumn=g.gridColumn;
        LauncherGrid::Item item{app,{},true,true};
        for (const auto& child:cfg.pinnedApps) if (child.groupId==g.id) item.children.append(child);
        std::sort(item.children.begin(),item.children.end(),[](const auto& a,const auto& b){return a.gridRow==b.gridRow?a.gridColumn<b.gridColumn:a.gridRow<b.gridRow;});
        items.append(item);
    }
    m_restoringPage=true;
    m_grid->setItems(items,cfg.gridColumns,cfg.gridRows,PinnedApps::pageCount(cfg));
    m_restoringPage=false;
    if (!m_openGroup.isEmpty()) openGroup(m_openGroup,m_groupGrid->currentPage());
}

void SearchWindow::setStatus(const QString& detail)
{
    if (!m_hint) return;
    m_hint->setToolTip(detail);
    QString text=detail;
    static const QRegularExpression counts(QStringLiteral("应用 (\\d+).*文件 (\\d+)"));
    const auto match=counts.match(detail);
    if (match.hasMatch()) text=QStringLiteral("索引 · %1 应用 · %2 文件").arg(match.captured(1),match.captured(2));
    else if (detail.contains("Enter") || detail.contains(QStringLiteral("呼出/隐藏"))) text=QStringLiteral("右键管理 · 搜索启动");
    static const QRegularExpression lineBreaks(QStringLiteral("[\\r\\n\\x{2028}\\x{2029}]+"));
    text.replace(lineBreaks, QStringLiteral(" · "));
    m_hint->setText(m_hint->fontMetrics().elidedText(text,Qt::ElideRight,m_hint->width()));
}

void SearchWindow::setHotkeyLabel(const QString& label)
{
    if (label.isEmpty()) {
        setStatus("Enter/双击 运行 · ↑↓ 选择 · Esc 隐藏 · 右键 更多操作");
    } else {
        setStatus(QString("%1 呼出/隐藏 · Enter/双击 运行 · ↑↓ 选择 · Esc 隐藏 · 右键 更多操作")
                            .arg(label));
    }
}

void SearchWindow::paintEvent(QPaintEvent*)
{
    if (!m_paintLogged && m_showLatency.isValid()) {
        m_paintLogged = true;
        const qint64 ms = m_showLatency.elapsed();
        if (ms > 30)
            Utils::log(QStringLiteral("show: 慢启动器 首次绘制 +%1ms").arg(ms));
    }
    if (m_skin && m_skin->active()) return;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addRoundedRect(QRectF(0.5, 0.5, width() - 1, height() - 1), 13, 13);
    p.fillPath(path, Theme::launcherColor("panel"));
    p.setPen(QPen(Theme::launcherColor("panelEdge"), 1));
    p.drawPath(path);

}

SearchWindow::BlurAction SearchWindow::blurAction(bool hadForeground, bool backToPrevious,
                                                 qint64 msSinceShow, bool menuVisible, bool capturing)
{
    if (menuVisible)
        return BlurAction::StayMenuOpen;      // 自己的右键菜单开着，这条失焦不是"点走了"
    if (capturing)
        return BlurAction::WaitCaptureEnds;   // F1 截图进行中：等它结束再收（--capturehold 那一支）
    // **拿到过前台之后的失焦就是真点走了，立刻收。** 以前这里只看"离上次呼出够不够 500ms"，
    // 于是呼出后 0.5 秒内点走一律被当成激活竞争吞掉，要等 600ms 的复查才收 ——
    // 他 2026-10-21 说的"隐藏的时候会卡一下"就是这个等待（本机日志里这一支一天 35 次）。
    const bool inGrace = msSinceShow >= 0 && msSinceShow < 500;
    // 从来没拿到过前台 = 我们压根没成为前台，这条失焦不是"点走了"；
    // 拿到过、但前台**回到了呼出之前那个窗口** = 我们的激活被 Windows 撤回去（前台锁）。
    // 这两种都是 #40 立的那一支：当场 hide 就变成"按了没出来"，所以先不动，宽限一过自己复查。
    if (inGrace && (!hadForeground || backToPrevious))
        return BlurAction::IgnoreActivationRace;
    return BlurAction::HideNow;
}

bool SearchWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result)
{
#ifdef Q_OS_WIN
    if (eventType == QByteArrayLiteral("windows_generic_MSG") && message && result) {
        auto* msg = static_cast<MSG*>(message);
        if (msg->message == WM_NCHITTEST) {
            // WM_NCHITTEST 携带物理屏幕坐标；光标位置可能已变化，不能用于本条消息。
            POINT nativePos{static_cast<short>(LOWORD(msg->lParam)),static_cast<short>(HIWORD(msg->lParam))};
            ScreenToClient(reinterpret_cast<HWND>(winId()),&nativePos);
            const qreal dpr=devicePixelRatioF();
            const QPoint pos(qRound(nativePos.x/dpr),qRound(nativePos.y/dpr));
            const auto interactive=[this,pos](QWidget* widget) {
                return widget && widget->isVisible() && QRect(widget->mapTo(this,QPoint()),widget->size()).contains(pos);
            };
            // 底栏贴边后，交互控件仍优先于窗口边缘缩放区域。
            if (interactive(m_settingsBtn) || interactive(m_pageBar) || interactive(m_input)
                || interactive(m_fileFilter) || interactive(m_clipHistoryBack)) {*result=HTCLIENT;return true;}
            constexpr int edge = 8;
            const bool left = pos.x() <= edge;
            const bool right = pos.x() >= width() - edge;
            const bool top = pos.y() <= edge;
            const bool bottom = pos.y() >= height() - edge;
            if (top && left) { *result = HTTOPLEFT; return true; }
            if (top && right) { *result = HTTOPRIGHT; return true; }
            if (bottom && left) { *result = HTBOTTOMLEFT; return true; }
            if (bottom && right) { *result = HTBOTTOMRIGHT; return true; }
            if (left) { *result = HTLEFT; return true; }
            if (right) { *result = HTRIGHT; return true; }
            if (top) { *result = HTTOP; return true; }
            if (bottom) { *result = HTBOTTOM; return true; }

            // 顶部空白边带作为标题区，输入框和设置入口仍保留正常点击行为。
            const auto areaInWindow = [this](QWidget* w) {
                return w ? QRect(w->mapTo(this, QPoint(0, 0)), w->size()) : QRect();
            };
            const QRect inputArea = areaInWindow(m_input);
            const QRect settingsArea = areaInWindow(m_settingsBtn);
            if (pos.y() < (m_skin && m_skin->active() ? m_skin->contentRect().top() : 64) && !inputArea.contains(pos)
                && !settingsArea.contains(pos)) {
                *result = HTCAPTION;
                return true;
            }
        }
    }
#else
    Q_UNUSED(eventType);
    Q_UNUSED(message);
    Q_UNUSED(result);
#endif
    return QWidget::nativeEvent(eventType, message, result);
}

bool SearchWindow::event(QEvent* e)
{
    if (e->type() == QEvent::ThemeChange && m_grid) {
        refreshSkin();
        rebuildHome();
    }

    if (e->type() == QEvent::WindowActivate)
        m_hadForeground = true;
    if (e->type() == QEvent::Hide && m_grid) {m_grid->cancelDrag();closeGroup();}
    if (e->type() == QEvent::WindowDeactivate) {
        if (m_grid) m_grid->cancelDrag();
        if (m_groupGrid) m_groupGrid->cancelDrag();
        if (QApplication::activePopupWidget() || QApplication::activeModalWidget()) return QWidget::event(e);
        // 设置页现在是非模态的，点去设置页时搜索框照样该收起（以前模态时不能这么判）
        const bool backToPrevious = m_prevFg
                                    && GetForegroundWindow() == reinterpret_cast<HWND>(m_prevFg);
        const BlurAction act = blurAction(m_hadForeground, backToPrevious,
                                          m_showTime.isValid() ? m_showTime.elapsed() : -1,
                                          m_menu && m_menu->isVisible(), CaptureState::isActive());
        Utils::log(QStringLiteral("hide: 失焦 → %1（拿到过前台=%2 距呼出=%3ms）")
                       .arg(act == BlurAction::HideNow ? QStringLiteral("立刻收")
                            : act == BlurAction::IgnoreActivationRace ? QStringLiteral("当激活竞争，600ms 后复查")
                            : act == BlurAction::WaitCaptureEnds ? QStringLiteral("等截图结束")
                            : QStringLiteral("菜单开着，不动"))
                           .arg(m_hadForeground ? 1 : 0)
                           .arg(m_showTime.isValid() ? m_showTime.elapsed() : -1));
        if (act == BlurAction::HideNow) {
            hide();
        } else if (act == BlurAction::WaitCaptureEnds) {
            if (m_captureHold && !m_captureHold->isActive())
                m_captureHold->start();   // 截图结束再收（见构造函数里的说明）
        } else if (act == BlurAction::IgnoreActivationRace) {
            // 宽限期里丢掉的这条失焦，以前没人再回头看，于是窗口能一直"可见但躲在别的程序后面"。
            // 那个状态本身没坏处，坏在它是"看不见却还活着"——下一次按热键的判据全靠它。
            // 所以宽限一过自己复查：确实不是活动窗口就收起。
            QTimer::singleShot(600, this, [this] {
                if (!isVisible() || isActiveWindow())
                    return;
                if (m_menu && m_menu->isVisible())
                    return;
                if (m_captureHold && CaptureState::isActive())
                    return;
                Utils::log(QStringLiteral("show: 失焦落在宽限里，复查后收起"));
                hide();
            });
        }
    }
    return QWidget::event(e);
}

bool SearchWindow::eventFilter(QObject* obj, QEvent* e)
{
    if (m_groupPanel && m_groupPanel->isVisible()) {
        if (e->type()==QEvent::KeyPress && static_cast<QKeyEvent*>(e)->key()==Qt::Key_Escape) {
            if (m_groupGrid->isDragging()) m_groupGrid->cancelDrag();else closeGroup();
            return true;
        }
        if (e->type()==QEvent::MouseButtonPress && !QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
            const auto pos=static_cast<QMouseEvent*>(e)->globalPosition().toPoint();
            if (!QRect(m_groupPanel->mapToGlobal(QPoint()),m_groupPanel->size()).contains(pos)) {
                closeGroup();if (obj!=m_settingsBtn) return true;
            }
        }
    }
    if (m_list && obj == m_list->viewport() && (e->type() == QEvent::Leave || e->type() == QEvent::Hide))
        static_cast<ResultDelegate*>(m_list->itemDelegate())->setActionHover();
    if (m_list && obj==m_list->viewport() && (e->type()==QEvent::MouseButtonPress || e->type()==QEvent::MouseButtonRelease
        || e->type()==QEvent::MouseButtonDblClick || e->type()==QEvent::MouseMove)) {
        auto* mouse=static_cast<QMouseEvent*>(e);
        auto* item=m_list->itemAt(mouse->pos());
        int hit=-1;bool pin=false;
        if (item) {
            const int index=item->data(Qt::UserRole).toInt();
            if (index>=0 && index<m_results.size() && hasResultActions(m_results[index])) {
                const auto row=m_list->visualItemRect(item);
                pin=actionRect(row,true).contains(mouse->pos());
                if ((actionRect(row,false).contains(mouse->pos()) &&
                     !PinnedApps::revealLabel(resultPinnedApp(m_results[index])).isEmpty())
                    || (pin && canPinResult(m_results[index]))) hit=index;
            }
        }
        if (e->type()==QEvent::MouseMove) {
            const QString hint = hit<0?QString():!pin?PinnedApps::revealLabel(resultPinnedApp(m_results[hit])):
                PinnedApps::isPinned(resultPinnedApp(m_results[hit]))?QStringLiteral("已固定"):QStringLiteral("固定到面板");
            static_cast<ResultDelegate*>(m_list->itemDelegate())->setActionHover(
                hit >= 0 ? m_list->model()->index(m_list->row(item), 0) : QModelIndex(), hit >= 0 && pin, hint);
        } else if (mouse->button()==Qt::LeftButton) {
            if (e->type()==QEvent::MouseButtonPress) {
                m_list->setProperty("actionPress",hit);m_list->setProperty("actionPin",pin);
                if (hit>=0) {m_list->setCurrentItem(item);return true;}
            } else {
                const int pressed=m_list->property("actionPress").isValid()?m_list->property("actionPress").toInt():-1;
                if (e->type()==QEvent::MouseButtonRelease) {
                    m_list->setProperty("actionPress",-1);
                    if (pressed>=0) {
                        if (hit==pressed && pin==m_list->property("actionPin").toBool()) resultAction(hit,pin);
                        return true;
                    }
                }
                if (hit>=0) return true;
            }
        }
    }
    if (obj==m_grid && e->type()==QEvent::KeyPress
        && static_cast<QKeyEvent*>(e)->key()==Qt::Key_Escape && !m_grid->isDragging()) {
        hide();
        return true;
    }
    if (m_fileLimit && e->type() == QEvent::KeyPress &&
        static_cast<QKeyEvent*>(e)->key() == Qt::Key_Escape &&
        (obj == m_input || obj == m_list || obj == m_list->viewport() || obj == this) &&
        !QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
        if (!static_cast<QKeyEvent*>(e)->isAutoRepeat())
            leaveFileResults();
        return true;
    }
    if (!m_clipHistoryAlias.isEmpty() && e->type() == QEvent::KeyPress &&
        static_cast<QKeyEvent*>(e)->key() == Qt::Key_Escape &&
        (obj == m_input || obj == m_clipHistoryBack || obj == m_list || obj == m_list->viewport() || obj == this) &&
        !QApplication::activePopupWidget() && !QApplication::activeModalWidget()) {
        if (!static_cast<QKeyEvent*>(e)->isAutoRepeat())
            leaveClipboardHistory();
        return true;
    }
    if (obj == m_input && e->type() == QEvent::KeyPress) {
        auto* ke = static_cast<QKeyEvent*>(e);
        if (m_homeScroll->isVisible() && (ke->key()==Qt::Key_PageUp || ke->key()==Qt::Key_PageDown)) {
            QApplication::sendEvent(m_grid,e);return true;
        }
        flushSearch();
        if ((ke->modifiers()&Qt::AltModifier) && (ke->key()==Qt::Key_P || ke->key()==Qt::Key_O)) {
            if (auto* item=m_list->currentItem()) resultAction(item->data(Qt::UserRole).toInt(),ke->key()==Qt::Key_P);
            return true;
        }
        if (m_homeScroll->isVisible() && (ke->key()==Qt::Key_Down || ke->key()==Qt::Key_Up
            || ke->key()==Qt::Key_Return || ke->key()==Qt::Key_Enter)) {
            m_grid->setFocus();
            QKeyEvent select(QEvent::KeyPress,Qt::Key_Right,Qt::NoModifier);
            QApplication::sendEvent(m_grid,&select);
            if (ke->key()==Qt::Key_Return || ke->key()==Qt::Key_Enter)
                QApplication::sendEvent(m_grid,ke);
            return true;
        }
        switch (ke->key()) {
        case Qt::Key_Escape:
            if (!ke->isAutoRepeat())
                hide();
            return true;
        case Qt::Key_Up:
            moveCurrent(-1);
            return true;
        case Qt::Key_Down:
            moveCurrent(1);
            return true;
        case Qt::Key_Return:
        case Qt::Key_Enter:
            // Ctrl+Enter 在剪贴板条目上多一步"顺手粘出去"
            if ((ke->modifiers() & Qt::ControlModifier) && pasteClipToPrevious())
                return true;
            // Ctrl+Shift+Enter 快捷以管理员身份启动应用
            if ((ke->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier)) == (Qt::ControlModifier | Qt::ShiftModifier)) {
                const int row = m_list->currentRow();
                if (row >= 0) {
                    const int idx = m_list->item(row)->data(Qt::UserRole).toInt();
                    if (idx >= 0 && idx < m_results.size()) {
                        const SearchResult& r = m_results[idx];
                        if (r.kind == SearchResult::App) {
                            const QString target = r.extra.isEmpty() ? r.target : r.extra;
                            bumpUsage(target);
                            saveUsage();
                            hide();
                            Platform::launchAsAdmin(target);
                            return true;
                        }
                    }
                }
            }
            activateCurrent();
            return true;
        default:
            break;
        }
    }
    return QWidget::eventFilter(obj, e);
}

// ---------- 结果构建 ----------

void SearchWindow::scheduleSearch()
{
    if (m_fileLimit)
        m_fileLimit = kFilePageSize;
    m_returnToMore = false;
    m_debounce->start();
}

// 输入框有 120ms 的去抖：打字快一点、立刻按回车，列表还停在"少一个字母"的那一版。
// 搜 shutdown 却"什么都搜不出来"就是这么来的（他 2026-10-19 报的）—— 那一版列表是空的，
// 回车自然什么也没启动，而那 120ms 还没到。
void SearchWindow::flushSearch()
{
    if (m_debounce && m_debounce->isActive()) {
        m_debounce->stop();
        runSearch();
    }
}

void SearchWindow::refreshLauncher()
{
    if (m_debounce) m_debounce->stop();
    runSearch();
}

void SearchWindow::addSection(const QString& text)
{
    SearchResult r;
    r.kind = SearchResult::Info;
    r.actionable = false;
    r.isSection = true;
    r.title = text;
    m_results.append(r);
}

void SearchWindow::addItem(const SearchResult& r)
{
    m_results.append(r);
    if (!hasResultActions(r)) return;
    const int index=m_results.size()-1;
    const auto sequence=m_searchSeq;
    const auto pinned=resultPinnedApp(r);
    QString path=pinned.iconPath.isEmpty()?pinned.targetPath:pinned.iconPath;
    if (r.kind==SearchResult::App && !PinnedApps::isSystemTarget(pinned)) path=r.extra.isEmpty()?r.target:r.extra;
    if (path.isEmpty() || PinnedApps::isAppsFolderTarget(path)) return;
    const qreal dpr=devicePixelRatioF();
    Utils::requestFileIcon(path,qCeil(28*dpr),this,[this,index,sequence,dpr](const QImage& image) {
        if (sequence!=m_searchSeq || index>=m_results.size() || image.isNull()) return;
        auto pix=QPixmap::fromImage(image);pix.setDevicePixelRatio(dpr);m_results[index].icon=QIcon(pix);m_list->viewport()->update();
    });
}

void SearchWindow::rebuildList()
{
    if (m_homeScroll)
        m_homeScroll->setVisible(false);
    static_cast<ResultDelegate*>(m_list->itemDelegate())->setActionHover();
    m_list->clear();
    int firstActionable = -1;
    for (int i = 0; i < m_results.size(); ++i) {
        const SearchResult& r = m_results[i];
        QListWidgetItem* it = new QListWidgetItem(m_list);
        if (r.isSection) {
            it->setData(Qt::UserRole, -1);
            it->setText(r.title);
        } else {
            it->setData(Qt::UserRole, i);
            it->setData(Qt::AccessibleTextRole, r.title);
            it->setData(Qt::AccessibleDescriptionRole, r.subtitle);
        }
        if (firstActionable < 0 && r.actionable && !r.isSection)
            firstActionable = i;
    }
    if (firstActionable >= 0) {
        m_list->setCurrentRow(firstActionable);
        // setCurrentRow 会把当前行滚到视口顶部，于是第一节的表头被推出屏幕
        // （常用面板看起来少了"网站"那一节）。选中保留，滚动条拉回顶部。
        m_list->verticalScrollBar()->setValue(m_list->verticalScrollBar()->minimum());
    }
    // 空查询又没有列表（配置里关掉了"呼出时显示常用列表"）：连控件一起藏掉，
    // 不然它自己的最小高度会把窗口撑住，缩不成"只有一个搜索框"
    m_list->setVisible(m_list->count() > 0 || !m_input->text().trimmed().isEmpty());
    updateHeight();
}

void SearchWindow::runSearch()
{
    m_debounce->stop();
    ++m_searchSeq;
    m_fileQuery.clear();
    m_results.clear();

    const QString q = halfWidth(m_input->text()).trimmed();
    const QString low = q.toLower();

    const QSettings cfg(Utils::dataDir() + "/config.ini", QSettings::IniFormat);
    m_filePreview = cfg.value("search/filePreview", 8).toInt();
    if (m_filePreview != 12 && m_filePreview != 20) m_filePreview = 8;
    m_webFallbackMode = cfg.value("search/webFallback", "always").toString();
    if (m_webFallbackMode != QLatin1String("empty") && m_webFallbackMode != QLatin1String("off"))
        m_webFallbackMode = QStringLiteral("always");
    m_fileTypeLabel.clear();
    m_fileFilter->setText(QStringLiteral("筛选"));
    m_fileFilter->setAccessibleDescription({});
    m_fileFilter->setVisible(cfg.value("search/showTypeFilter", true).toBool());
    m_defaultFileType.clear();
    m_interpretFileFilters = true;
    const int previousFileLimit = std::exchange(m_fileLimit, 0);

    const auto clipAlias = HotaruNativeHost::clipboardSearchAlias();
    if (!m_clipHistoryAlias.isEmpty() && m_clipHistoryAlias != clipAlias) {
        m_clipHistoryAlias.clear();
        m_input->setPlaceholderText(QStringLiteral("搜索固定软件、应用、文件或网址"));
    }
    m_clipHistoryBack->setVisible(!m_clipHistoryAlias.isEmpty());
    if (!clipAlias.isEmpty() && (low == clipAlias || !m_clipHistoryAlias.isEmpty())) {
        m_homeScroll->hide();
        m_pageBar->hide();
        showClipboardResults();
        rebuildList();
        return;
    }
    const auto launcher = PinnedApps::config();
    if (q.isEmpty() && !m_fileViewRequested) {
        m_fileLimit = 0;
        // 每次刷新读取设置，避免呼出、清空搜索或关闭设置后又强制显示网格。
        const bool showGrid = cfg.value("ui/favoritesOnEmpty", true).toBool();
        if (showGrid) rebuildHome();
        else { m_grid->cancelDrag(); closeGroup(); }
        m_homeScroll->setVisible(showGrid);
        m_list->setVisible(false);
        m_pageBar->setVisible(showGrid);
        updateHeight();
        return;
    }
    if (m_homeScroll)
        m_homeScroll->setVisible(false);

    m_pageBar->setVisible(false);
    // @ 只列出已认证且启用文件分享的设备；此分支不启动文件索引，避免异步结果覆盖设备选择。
    if (low.startsWith(QLatin1Char('@')) && HotaruNativeHost::enabled(QStringLiteral("lan-files"))) {
        const QString prefix = q.mid(1).trimmed();
        addSection(QStringLiteral("── 局域网文件发送 ──"));
        const auto devices = HotaruNativeHost::peers(kHotaruFeatureFiles);
        int added = 0;
        for (const HotaruNativePeer& peer : devices) {
            if (!prefix.isEmpty() && !peer.name.startsWith(prefix, Qt::CaseInsensitive))
                continue;
            SearchResult item;
            item.kind = SearchResult::NativePeer;
            item.title = peer.name.isEmpty() ? QStringLiteral("未命名设备") : peer.name;
            item.subtitle = QStringLiteral("%1 · 已配对 · 选择文件或文件夹发送").arg(peer.address);
            item.target = QString::fromLatin1(peer.id.toBase64());
            item.icon = letterIcon(QStringLiteral("发"), QColor(46, 160, 120));
            addItem(item);
            ++added;
        }
        if (!added) {
            SearchResult empty;
            empty.kind = SearchResult::Info;
            empty.actionable = false;
            empty.title = QStringLiteral("没有可发送的已配对设备");
            empty.subtitle = QStringLiteral("请确认设备已配对、在线，并启用了文件分享。");
            addItem(empty);
        }
        rebuildList();
        return;
    }
    // 搜索到的工具继续使用现有 DLL 插件入口。
    // 索引指的是 PluginHost::scan() 里那一条 —— 九个自带工具现在也是插件，这里没有特判。
    const auto addToolRow = [this](int i) {
        const PluginHost::Meta& td = PluginHost::scan()[i];
        SearchResult r;
        r.kind = SearchResult::Command;
        r.title = QStringLiteral("打开 %1").arg(td.name);
        r.subtitle = td.desc;
        r.target = QStringLiteral("tool:%1").arg(td.id);
        r.icon = letterIcon(td.name, td.color);
        addItem(r);
    };

    // 插件目录里"通过检查"的那几条的下标，卡片墙和这里共用同一个顺序。
    // 没通过的不在结果里（工具页那面会单独把原因写出来），但也不能因为它就少一张卡。
    QVector<int> toolIndices;
    {
        const auto& metas = PluginHost::scan();
        for (int i = 0; i < metas.size(); ++i) {
            const auto& meta = metas[i];
            const auto& known = PluginHost::shortcuts();
            const bool managed = std::any_of(known.cbegin(), known.cend(), [&](const auto& item) { return item.id == meta.id; });
            if (meta.ok() && !PluginHost::isDisabled(meta.id) && (!managed || PluginHost::shortcutAvailable(meta.id)))
                toolIndices << i;
        }
    }

    const QString tok0 = low.section(QLatin1Char(' '), 0, 0);

    // rescan 命令行
    if (tok0 == "rescan") {
        SearchResult r;
        r.kind = SearchResult::Command;
        r.title = "rescan — 重新扫描应用与文件索引";
        r.subtitle = "按 Enter 开始（桌面/开始菜单快捷方式 + 常用目录文件索引）";
        r.target = "rescan";
        r.icon = glyphIcon(ActionGlyph::Refresh);
        addItem(r);
        rebuildList();
        return;
    }

    // 专用带参结果只使用启动时已验证的兼容插件。
    for (const auto& shortcut : PluginHost::shortcuts()) {
        const auto payload = q.mid(tok0.size()).trimmed();
        if (!shortcut.acceptsText || payload.isEmpty() || !shortcut.words.contains(tok0) ||
            !PluginHost::shortcutAvailable(shortcut.id))
            continue;
        SearchResult row;
        row.kind = SearchResult::Command;
        row.target = QStringLiteral("tool:") + shortcut.id;
        row.title = QStringLiteral("打开 %1").arg(shortcut.label);
        row.subtitle = QStringLiteral("按 Enter 将 %1 个字符交给插件").arg(payload.size());
        row.extra = payload;
        row.icon = letterIcon(shortcut.label, QColor(90, 140, 220));
        addItem(row);
        rebuildList();
        return;
    }

    // 工具直达：卡片墙那些事，搜名字或关键词都能打开。
    // 现在九个自带工具和别人写的插件是同一张表（PluginHost::scan()），这里没有"内置"特判。
    // 三条规矩都是吃过亏才立起来的（2026-10-16 起，直达**没有"独占整页"这个特权了**，见下面那处注释；
    // 但前两条反而更要紧 —— 命中错了不再是"把别人的挤掉"，而是"第一行摆错东西"，回车就点错了）：
    // ① 命中只认开头（matchStart）—— 中段撞上是"名字里正好含这几个字母"，
    //    把它摆到第一行会把用户要的那个顶掉（搜 renwu 想要任务管理器，却被「开机启动分析」
    //    的关键词"计划任务"当成直达）；
    // ② 只有"整条查询就是这个工具名/关键词"（或关键词后面带空格接参数）才算直达，
    //    否则只算松散命中、排在末尾那一节；
    // ③ 拼音直达只认主读音（Pinyin::matchStart）—— 表里那些生僻读法没资格占第一行：
    //    搜 An 想要 Antigravity，结果「广告弹窗」的关键词"广告"有个读法 an（广 = guang,yan,an）
    //    被判成直达。
    // 网站那一节要用的东西先算出来：它得能在"工具直达"之前说话（见下面 webKeywordWins 那条）。
    const QVector<WebEntry> webs = WebShortcuts::loadWebs();
    const QString webTok = low.section(' ', 0, 0);
    // 显式配在网站上的关键字，优先级高于"工具名的首字母拼音"：配的 `gg` 就是 Google，
    // 不该被「广告弹窗」（guang gao → 首字母 gg）用拼音抢走整页。工具那边还有 `ggp`、`广告` 两条路。
    bool webKeywordWins = false;
    for (const WebEntry& w : webs)
        if (w.keys.contains(webTok) || w.name.compare(webTok, Qt::CaseInsensitive) == 0)
            webKeywordWins = true;

    m_interpretFileFilters = !webKeywordWins && !WebShortcuts::looksLikeUrl(q);
    const auto types = m_interpretFileFilters ? FileIndexer::typeExpression(q).types : QStringList{};
    if (m_fileViewRequested || !types.isEmpty()) {
        m_fileLimit = previousFileLimit ? previousFileLimit : kFilePageSize;
        m_defaultFileType = m_selectedFileType.isEmpty()
            ? cfg.value("search/defaultFileType", "all").toString() : m_selectedFileType;
        if (!FileFilters::find(m_defaultFileType)) m_defaultFileType = QStringLiteral("all");
        QStringList labels;
        for (const auto& id : types.isEmpty() ? QStringList{m_defaultFileType} : types)
            labels << FileFilters::find(id)->label;
        labels.removeDuplicates();
        m_fileTypeLabel = labels.join(QStringLiteral(" · "));
        m_fileFilter->setText(m_fileTypeLabel);
        m_fileFilter->setAccessibleDescription(m_fileTypeLabel);
        rebuildList();
        startFileSearch(q);
        return;
    }
    m_fileLimit = 0;
    m_fileViewRequested = false;
    m_selectedFileType.clear();

    QVector<int> toolLoose;
    QVector<int> toolExact;   // 工具直达命中的那几条。**只算不发** —— 谁排第一由下面那段决定
    {
        const auto& metas = PluginHost::scan();
        if (low == QStringLiteral("工具") || low == QStringLiteral("tools")
            || low == QStringLiteral("工具箱")) {   // 想看全部就搜"工具"
            addSection(QStringLiteral("工具"));
            for (const int i : std::as_const(toolIndices))
                addToolRow(i);
            rebuildList();
            return;
        }
        for (const int i : std::as_const(toolIndices)) {
            const PluginHost::Meta& td = metas[i];
            const QString name = td.name.toLower();
            bool hitExact = (low == name);
            bool hitLoose = low.contains(name);
            for (const auto& shortcut : PluginHost::shortcuts())
                if (shortcut.id == td.id && shortcut.words.contains(low))
                    hitExact = true;
            // reg 的带参旧命令已退役；注册表操作只在插件详情页执行。
            if (td.id == QLatin1String("registry") && tok0 == QLatin1String("reg") && low != tok0)
                continue;
            for (const QString& kw : td.keywords) {
                const QString k = kw.toLower();
                if (k.isEmpty())
                    continue;
                if (low == k || low.startsWith(k + QLatin1Char(' ')))
                    hitExact = true;
                if (low.contains(k))
                    hitLoose = true;
            }
            // 拼音直达：cipanqingli / cpql 也算"就要这个工具"。工具就卡片墙那几件事，
            // 命中面比应用列表窄得多，所以首字母也当直达（应用那边首字母只排第三档）。
            if (!hitExact && Pinyin::usableQuery(low)) {
                if (Pinyin::matchStart(td.name, low) != Pinyin::None)
                    hitExact = true;
                else
                    for (const QString& kw : td.keywords)
                        if (Pinyin::matchStart(kw, low) != Pinyin::None) {
                            hitExact = true;
                            break;
                        }
            }
            if (hitExact)
                toolExact << i;
            else if (hitLoose)
                toolLoose << i;
        }
    }

    // 应用匹配。从原来"应用搜索"那一段搬到这里，是因为"谁排第一"要同时知道
    // 直达命中没有和应用命中没有 —— 在发射点之后才算就来不及了。
    struct Match { int score; int idx; };    QVector<Match> ms;
    for (int i = 0; i < m_apps.size(); ++i) {
        const auto& app = m_apps[i];
        const int s = scoreApp(app, low);
        if (s < 0 || (app.category == QLatin1String("system") && PinnedApps::isAppsFolderTarget(app.target)
                      && !PinnedApps::supportsTarget(app.target)))
            continue;
        ms.append({s, i});
    }
    std::sort(ms.begin(), ms.end(), [this](const Match& a, const Match& b) {
        const bool sa = m_apps[a.idx].category == QLatin1String("system");
        const bool sb = m_apps[b.idx].category == QLatin1String("system");
        if (sa != sb)
            return sa;
        if (a.score != b.score)
            return a.score < b.score;
        const int ua = m_usage.value(usageKey(m_apps[a.idx].lnkPath, m_apps[a.idx].target), 0);
        const int ub = m_usage.value(usageKey(m_apps[b.idx].lnkPath, m_apps[b.idx].target), 0);
        if (ua != ub)
            return ua > ub;
        return m_apps[a.idx].name.size() < m_apps[b.idx].name.size();
    });

    // 节的先后（他 2026-10-21 拍的）：**没命中直达时应用第一、网站第二**；
    // 命中工具直达时直达仍占第一行、回车还是它（10-19 定的一条，他这次选的是"别让位"）。
    // 快捷搜索只取第一个完整词，后续内容不会拼接到目标地址或命令参数。
    // 兜底那条以前单独甩在整个列表最末尾，等于"网站"这一类排到了最后 —— 现在三条挨着放。
    // webs / webTok 在工具那一节之前就算好了。
    // 这一组**以前没有表头**：那几行直接跟在上一节的表头（搜 `b64` 时就是"工具"）底下，
    // 看着像工具的结果。补一个快捷搜索分组表头。
    for (const WebEntry& w : webs) {
        if (!w.keys.contains(webTok) && w.name.compare(webTok, Qt::CaseInsensitive) != 0)
            continue;
        addSection(QStringLiteral("── 快捷搜索 ──"));
        SearchResult r;
        r.kind = SearchResult::QuickSearch;
        r.title = w.name;
        const QString target = w.target.isEmpty() ? w.url : w.target;
        const QString typeLabel = w.targetType == QLatin1String("folder") ? QStringLiteral("磁盘文件夹")
            : w.targetType == QLatin1String("app") ? QStringLiteral("应用或脚本") : QStringLiteral("网页");
        r.subtitle = QStringLiteral("快捷搜索 · %1 · %2").arg(typeLabel, target);
        r.target = target;
        r.extra = w.targetType;
        r.icon = w.targetType == QLatin1String("folder") ? QApplication::style()->standardIcon(QStyle::SP_DirIcon)
            : w.targetType == QLatin1String("app") ? Utils::cachedFileIcon(target) : letterIcon(w.name, colorForKind(target));
        if (r.icon.isNull()) r.icon = letterIcon(w.name, colorForKind(target));
        addItem(r);
        break;
    }

    const bool toolFirst = !toolExact.isEmpty() && !webKeywordWins;
    if (toolFirst) {
        addSection(QStringLiteral("工具"));
        for (const int i : std::as_const(toolExact))
            addToolRow(i);
        // 松散命中的那几个并进**同一节**（强的在前、弱的在后），末尾那个"工具"标题就不再重复
        for (const int i : std::as_const(toolLoose))
            addToolRow(i);
        toolLoose.clear();
    }

    // 固定软件与面板文件夹使用同一节搜索结果，但保留不同 kind：名称、分类和目标路径均可匹配。
    // 真实磁盘目录可以定位/固定，面板文件夹只能打开和管理分组；固定项始终参与搜索。
    {
        struct PinnedMatch { int score = 99; PinnedApp app; };
        QVector<PinnedMatch> matches;
        for (const PinnedApp& app : PinnedApps::load()) {
            if (!app.enabled)
                continue;
            const QString title = app.title.toLower();
            const QString category = app.category.toLower();
            const QString path = app.targetPath.toLower();
            int score = -1;
            if (title.startsWith(low))
                score = 0;
            else if (title.contains(low))
                score = 1;
            else if (category.contains(low))
                score = 2;
            else if (QFileInfo(path).fileName().contains(low))
                score = 3;
            else if (path.contains(low))
                score = 4;
            if (score >= 0)
                matches.append({score, app});
        }
        std::sort(matches.begin(), matches.end(), [](const PinnedMatch& a, const PinnedMatch& b) {
            if (a.score != b.score)
                return a.score < b.score;
            return a.app.title.toLower() < b.app.title.toLower();
        });
        bool addedPinnedSection = false;
        if (!matches.isEmpty()) {
            addSection(QStringLiteral("── 固定项 ──"));
            addedPinnedSection = true;
            for (const PinnedMatch& match : matches) {
                const PinnedApp& app = match.app;
                SearchResult r;
                r.kind = SearchResult::PinnedApp;
                r.title = app.title;
                r.subtitle = PinnedApps::targetExists(app)
                    ? (app.category.isEmpty() ? app.targetPath : QStringLiteral("%1 · %2").arg(app.category, app.targetPath))
                    : QStringLiteral("目标当前不可用 · %1").arg(app.targetPath);
                r.target = app.id;
                const QString iconPath = app.iconPath.isEmpty() ? app.targetPath : app.iconPath;
                r.icon = Utils::cachedFileIcon(iconPath);
                if (r.icon.isNull())
                    r.icon = letterIcon(app.title, QColor(30, 150, 220));
                addItem(r);
            }
        }
        for (const auto& group : PinnedApps::config().groups) {
            if (!group.title.contains(low, Qt::CaseInsensitive))
                continue;
            if (!addedPinnedSection) {
                addSection(QStringLiteral("── 固定项 ──"));
                addedPinnedSection = true;
            }
            SearchResult r;
            r.kind = SearchResult::PinnedGroup;
            r.title = group.title;
            r.subtitle = QStringLiteral("面板文件夹 · 固定面板");
            r.target = group.id;
            r.icon = QApplication::style()->standardIcon(QStyle::SP_DirIcon);
            addItem(r);
        }
    }

    if (!ms.isEmpty())
        addSection("── 应用 ──");
    QStringList systemTargets;
    int shownApps = 0;
    for (int k = 0; k < ms.size() && shownApps < 8; ++k) {
        const auto& a = m_apps[ms[k].idx];
        if (!a.target.isEmpty()) {
            const QString key = QDir::cleanPath(QDir::fromNativeSeparators(a.target)).toCaseFolded()
                                + QLatin1Char('\n') + a.args.trimmed();
            if (systemTargets.contains(key))
                continue;
            if (a.category == QLatin1String("system"))
                systemTargets.append(key);
        }
        ++shownApps;
        SearchResult r;
        r.kind = SearchResult::App;
        r.title = a.name;
        r.subtitle = !a.description.isEmpty() ? a.description : a.target.isEmpty() ? a.lnkPath : a.target;
        r.target = a.target;
        r.extra = a.lnkPath;
        r.systemId = a.systemId;
        r.appIconPath = a.iconFile;
        if (!a.iconFile.isEmpty())
            r.icon = QIcon(a.iconFile);
        else if (a.category == QLatin1String("system")
                 || a.category == QLatin1String("appsfolder"))
            r.icon = Utils::letterIcon(a.name, QColor(31, 141, 160));
        addItem(r);
    }

    if (WebShortcuts::looksLikeUrl(q)) {
        SearchResult r;
        r.kind = SearchResult::Web;
        r.title = WebShortcuts::normalizeUrl(q);
        r.subtitle = "在默认浏览器打开网址";
        r.target = WebShortcuts::normalizeUrl(q);
        r.icon = letterIcon("网", QColor(31, 141, 160));
        addItem(r);
    }
    if (!toolLoose.isEmpty()) {
        addSection(QStringLiteral("工具"));
        for (const int i : std::as_const(toolLoose))
            addToolRow(i);
    }

    if (low.size() >= 2 && m_webFallbackMode == QLatin1String("always"))
        addWebFallback(q);

    // 文件搜索（≥2 个字符才搜，避免太泛）：丢到线程池，结果稍后插回列表
    if (low.size() >= 2)
        startFileSearch(q);

    if (m_results.isEmpty()) {
        SearchResult r;
        r.kind = SearchResult::Info;
        r.actionable = false;
        r.title = "无匹配结果";
        addItem(r);
    }
    rebuildList();
}

void SearchWindow::addWebFallback(const QString& query)
{
    SearchResult row;
    row.kind = SearchResult::Web;
    row.extra = QStringLiteral("search-engine");
    row.title = QStringLiteral("用搜索引擎搜索 “%1”").arg(query);
    row.target = WebShortcuts::engineSearchUrl(query);
    row.subtitle = row.target;
    row.icon = glyphIcon(ActionGlyph::Globe);
    addItem(row);
}

void SearchWindow::showFileFilters()
{
    flushSearch();
    QMenu menu(m_fileFilter);
    Theme::bindLauncherMenu(&menu);
    auto* choices = new QActionGroup(&menu);
    const auto q = halfWidth(m_input->text()).trimmed();
    const auto types = m_interpretFileFilters ? FileIndexer::typeExpression(q).types : QStringList{};
    const auto current = types.size() == 1 ? types.first() : types.isEmpty() ? m_defaultFileType : QString();
    for (const auto& option : FileFilters::options()) {
        auto* action = menu.addAction(option.label);
        choices->addAction(action);
        action->setCheckable(true);
        action->setChecked(m_fileLimit && option.id == current);
        connect(action, &QAction::triggered, this, [this, id = option.id] {
            if (m_interpretFileFilters) {
                const auto expression = FileIndexer::typeExpression(halfWidth(m_input->text()).trimmed());
                if (!expression.types.isEmpty()) m_input->setText(expression.remainder);
            }
            m_selectedFileType = id;
            m_fileViewRequested = true;
            m_fileLimit = kFilePageSize;
            runSearch();
            m_input->setFocus();
        });
    }
    if (m_fileLimit) {
        menu.addSeparator();
        menu.addAction(glyphIcon(ActionGlyph::Back), QStringLiteral("清除筛选并返回综合搜索"),
                       this, &SearchWindow::leaveFileResults);
    }
    m_menu = &menu;
    menu.exec(m_fileFilter->mapToGlobal(QPoint(0, m_fileFilter->height())));
    m_menu = nullptr;
}

// 深索引有数百万条，一次扫描上百毫秒：放到线程池里跑，输入不卡；
// 同一时刻只允许一个在跑，跑完若期间又换了查询就用最新输入重来一次
void SearchWindow::startFileSearch(const QString& q)
{
    m_fileQuery = q;
    if (m_fileSearchBusy) {
        m_pendingFileQuery = q;
        m_pendingFileSeq = m_searchSeq;
        return;
    }
    m_fileSearchBusy = true;
    const quint64 seq = m_searchSeq;
    const int limit = m_fileLimit;
    const int preview = m_filePreview;
    const QString defaultType = m_defaultFileType;
    const bool interpretFilters = m_interpretFileFilters;
    const int previouslyShown = limit ? std::count_if(m_results.cbegin(), m_results.cend(),
        [](const SearchResult& row) { return row.kind == SearchResult::File; }) : 0;
    auto* watcher = new QFutureWatcher<FileIndexer::SearchPage>(this);
    connect(watcher, &QFutureWatcher<FileIndexer::SearchPage>::finished, this,
            [this, watcher, seq, q, previouslyShown] {
                auto page = watcher->result();
                watcher->deleteLater();
                m_fileSearchBusy = false;
                const QString current = halfWidth(m_input->text()).trimmed();
                const auto pending = std::exchange(m_pendingFileQuery, QString());
                const auto pendingSeq = std::exchange(m_pendingFileSeq, quint64(0));
                if (pendingSeq == m_searchSeq && current == pending)
                    startFileSearch(pending);
                if (seq == m_searchSeq && current == q)
                    updateFileResults(page.entries, page.hasMore, previouslyShown);
            });
    watcher->setFuture(QtConcurrent::run([q, limit, preview, defaultType, interpretFilters] {
        return FileIndexer::instance().searchPage(q, limit ? limit : preview, limit ? 0 : 2,
                                                   defaultType, interpretFilters);
    }));
}

void SearchWindow::updateFileResults(const QVector<FileEntry>& files, bool hasMore, int previouslyShown)
{
    const int oldRow = m_list->currentRow();
    const SearchResult selected = m_results.value(oldRow);
    const bool conditionalWeb = m_webFallbackMode == QLatin1String("empty");
    m_results.erase(std::remove_if(m_results.begin(), m_results.end(), [conditionalWeb](const SearchResult& row) {
        return row.kind == SearchResult::File || row.extra == QLatin1String("file-section")
            || row.target.startsWith(QLatin1String("file-results:"))
            || (conditionalWeb && row.extra == QLatin1String("search-engine"))
            || (row.kind == SearchResult::Info && row.title == QStringLiteral("无匹配结果"));
    }), m_results.end());
    const auto where = std::find_if(m_results.cbegin(), m_results.cend(), [](const SearchResult& row) {
        return row.kind == SearchResult::Web && row.extra == QLatin1String("search-engine");
    });
    int pos = int(std::distance(m_results.cbegin(), where));
    const auto action = [this, &pos](const QString& title, const QString& target, ActionGlyph glyph) {
        SearchResult row;
        row.kind = SearchResult::Command;
        row.title = title;
        row.target = target;
        row.icon = glyphIcon(glyph);
        m_results.insert(pos++, row);
    };
    if (m_fileLimit)
        action(QStringLiteral("返回综合搜索 · %1").arg(m_fileTypeLabel), QStringLiteral("file-results:back"), ActionGlyph::Back);
    if (!files.isEmpty()) {
        SearchResult head;
        head.actionable = false;
        head.isSection = true;
        head.extra = QStringLiteral("file-section");
        head.title = QStringLiteral("── 文件 ──");
        m_results.insert(pos++, head);
    } else if (m_fileLimit) {
        SearchResult empty;
        empty.actionable = false;
        empty.extra = QStringLiteral("file-section");
        empty.title = QStringLiteral("无匹配文件");
        m_results.insert(pos++, empty);
    }
    const int firstFile = pos;
    for (const FileEntry& file : files) {
        SearchResult result;
        result.kind = SearchResult::File;
        result.title = file.name;
        result.subtitle = file.path;
        result.target = file.path;
        result.icon = file.isDir ? style()->standardIcon(QStyle::SP_DirIcon)
                                 : Utils::cachedFileIcon(file.path);
        m_results.insert(pos++, result);
    }
    if (hasMore)
        action(m_fileLimit ? QStringLiteral("继续加载文件") : QStringLiteral("查看更多文件"),
               QStringLiteral("file-results:more"), ActionGlyph::More);
    if (conditionalWeb && !m_fileLimit && files.isEmpty()
        && std::none_of(m_results.cbegin(), m_results.cend(), [](const SearchResult& row) {
            return row.actionable && !row.isSection;
        }))
        addWebFallback(m_fileQuery);
    if (m_results.isEmpty()) {
        SearchResult empty;
        empty.title = QStringLiteral("无匹配结果");
        empty.actionable = false;
        addItem(empty);
    }
    rebuildList();
    if (m_fileLimit && selected.target == QLatin1String("file-results:more")
        && previouslyShown < files.size()) {
        m_list->setCurrentRow(firstFile + previouslyShown);
        return;
    }
    if (m_fileLimit && oldRow < 0 && !files.isEmpty())
        m_list->setCurrentRow(firstFile);
    const bool returnToMore = std::exchange(m_returnToMore, false);
    for (int i = 0; i < m_results.size(); ++i) {
        const auto& result = m_results[i];
        if ((returnToMore && result.target == QLatin1String("file-results:more"))
            || (!returnToMore && oldRow >= 0 && selected.actionable && !selected.isSection
                && selected.extra != QLatin1String("search-engine") && result.kind == selected.kind
                && result.target == selected.target && result.title == selected.title && result.extra == selected.extra)) {
            m_list->setCurrentRow(i);
            break;
        }
    }
}

void SearchWindow::leaveFileResults()
{
    if (m_interpretFileFilters) {
        const auto expression = FileIndexer::typeExpression(halfWidth(m_input->text()).trimmed());
        if (!expression.types.isEmpty()) m_input->setText(expression.remainder);
    }
    m_fileLimit = 0;
    m_fileViewRequested = false;
    m_selectedFileType.clear();
    m_returnToMore = true;
    runSearch();
    m_input->setFocus();
}

// ---------- 激活 ----------

int SearchWindow::firstActionableRow() const
{
    for (int i = 0; i < m_list->count(); ++i) {
        const int idx = m_list->item(i)->data(Qt::UserRole).toInt();
        if (idx >= 0 && idx < m_results.size() && m_results[idx].actionable
            && m_results[idx].kind != SearchResult::Info)
            return i;
    }
    return -1;
}

void SearchWindow::moveCurrent(int dir)
{
    int row = m_list->currentRow();
    if (row < 0)
        row = firstActionableRow();
    int steps = m_list->count();
    while (steps-- > 0) {
        row += dir;
        if (row < 0 || row >= m_list->count())
            return;
        const int idx = m_list->item(row)->data(Qt::UserRole).toInt();
        if (idx >= 0 && idx < m_results.size() && m_results[idx].actionable
            && m_results[idx].kind != SearchResult::Info) {
            m_list->setCurrentRow(row);
            return;
        }
    }
}

void SearchWindow::activateCurrent()
{
    flushSearch();          // 先把还压着的那一拍补上，别拿"少一个字母"的旧列表当结果
    const int row = m_list->currentRow();
    if (row < 0)
        return;
    activateRow(row);
}

void SearchWindow::leaveClipboardHistory()
{
    if (m_clipHistoryAlias.isEmpty())
        return;
    const auto alias = std::exchange(m_clipHistoryAlias, QString{});
    m_input->setPlaceholderText(QStringLiteral("搜索固定软件、应用、文件或网址"));
    m_input->setText(alias);
    m_input->setFocus();
    runSearch();
}

void SearchWindow::showClipboardResults()
{
    auto& store = ClipboardStore::instance();
    const bool history = !m_clipHistoryAlias.isEmpty();
    QSet<QString> shown;
    QString filter = history ? m_input->text().trimmed() : QString{};
    std::optional<bool> fromLan;
    for (const auto& label : {QStringLiteral("本机"), QStringLiteral("局域网")}) {
        if (filter == label || filter.startsWith(label + QLatin1Char(' '))) {
            fromLan = label == QStringLiteral("局域网");
            filter = filter.mid(label.size()).trimmed();
            break;
        }
    }
    auto info = [this](const QString& title, const QString& subtitle = {}) {
        SearchResult row;
        row.title = title;
        row.subtitle = subtitle;
        row.actionable = false;
        addItem(row);
    };
    auto itemRow = [this, &store](const ClipboardStore::Item& item, const QString& target, const QImage& thumbnail = {}, const QString& source = {}) {
        SearchResult row;
        row.kind = SearchResult::Command;
        row.target = target;
        row.title = item.isImage
            ? (item.bytes > 0 ? ClipboardStore::summary(item) : QStringLiteral("图片 %1×%2").arg(item.w).arg(item.h))
            : item.text.left(320);
        row.subtitle = (source.isEmpty() ? (item.fromLan ? QStringLiteral("局域网") : QStringLiteral("本机")) : source) +
            (item.when.isValid() ? QStringLiteral(" · ") + item.when.toString(QStringLiteral("MM-dd HH:mm")) : QString{});
        row.icon = thumbnail.isNull() ? store.iconFor(item) : QIcon(QPixmap::fromImage(thumbnail));
        if (row.icon.isNull())
            row.icon = letterIcon(QStringLiteral("剪"), QColor(150, 110, 220));
        addItem(row);
    };
    if (!history) {
        const bool online = !HotaruNativeHost::peers(kHotaruFeatureClipboard).isEmpty();
        addSection(online ? QStringLiteral("当前剪贴板 · 局域网已连接") : QStringLiteral("当前剪贴板 · 暂无在线同步设备"));
        auto live = store.liveItems();
        std::stable_sort(live.begin(), live.end(), [](const auto& a, const auto& b) { return a.item.when > b.item.when; });
        const bool same = live.size() == 2 &&
            ClipboardStore::stableId(live[0].item) == ClipboardStore::stableId(live[1].item);
        for (const auto& entry : live) {
            const auto id = ClipboardStore::stableId(entry.item);
            if (shown.contains(id))
                continue;
            shown.insert(id);
            const auto source = same ? QStringLiteral("本机与局域网 · 当前")
                : entry.item.fromLan ? QStringLiteral("局域网 · 当前") : QStringLiteral("本机 · 当前");
            itemRow(entry.item, QStringLiteral("clip:live:") + ClipboardStore::liveId(entry.item), entry.thumbnail, source);
        }
    } else {
        addSection(QStringLiteral("完整记录 · 按 Esc 返回 · 支持按文本或来源筛选"));
    }
    const int limit = history ? m_clipHistoryLimit : 5;
    int hits = 0;
    const auto now = QDateTime::currentDateTime();
    for (const auto& item : store.items()) {
        const auto id = ClipboardStore::stableId(item);
        if (shown.contains(id) || ClipboardStore::expired(item, store.keepDays(), now) ||
            (fromLan && *fromLan != item.fromLan) ||
            (!filter.isEmpty() && (item.isImage || !item.text.contains(filter, Qt::CaseInsensitive))))
            continue;
        if (++hits > limit)
            break;
        shown.insert(id);
        itemRow(item, QStringLiteral("clip:item:") + id);
    }
    if (hits == 0 && (history || shown.isEmpty()))
        info(history ? QStringLiteral("没有匹配的历史记录") : QStringLiteral("暂无剪贴板内容"),
             store.enabled() ? QString{} : QStringLiteral("可在剪贴板插件设置中开启记录"));
    if (!history || hits > limit) {
        SearchResult row;
        row.kind = SearchResult::Command;
        row.title = history ? QStringLiteral("加载更多") : QStringLiteral("打开完整记录");
        row.subtitle = history ? QString{} : QStringLiteral("Enter 恢复 · Ctrl+Enter 粘贴 · 完整记录支持筛选");
        row.icon = glyphIcon(history ? ActionGlyph::More : ActionGlyph::History);
        row.target = history ? QStringLiteral("clip:next") : QStringLiteral("clip:more");
        addItem(row);
    }
}

bool SearchWindow::restoreClipboardResult(const QString& target)
{
    const auto alias = HotaruNativeHost::clipboardSearchAlias();
    const bool inView = !alias.isEmpty() &&
        (m_clipHistoryAlias == alias || halfWidth(m_input->text()).trimmed().compare(alias, Qt::CaseInsensitive) == 0);
    bool ok = false;
    if (inView && target.startsWith(QLatin1String("clip:live:"))) {
        ok = ClipboardStore::instance().restoreLive(target.mid(10));
    } else if (inView && target.startsWith(QLatin1String("clip:item:"))) {
        ok = ClipboardStore::instance().restore(target.mid(10));
    }
    if (!ok) {
        runSearch();
        const auto message = QStringLiteral("这条剪贴板记录已不可用，请重新选择。");
        setStatus(message);
        QToolTip::showText(m_input->mapToGlobal(QPoint(0, m_input->height())), message, m_input);
    }
    return ok;
}

QString SearchWindow::currentCommandTarget() const
{
    const int row = m_list->currentRow();
    if (row < 0 || row >= m_list->count())
        return QString();
    const int idx = m_list->item(row)->data(Qt::UserRole).toInt();
    if (idx < 0 || idx >= m_results.size())
        return QString();
    const SearchResult& r = m_results[idx];
    return r.kind == SearchResult::Command ? r.target : QString();
}

// 放回剪贴板后，把输入焦点还给呼出启动器之前的那个窗口，再补一次 Ctrl+V。
// 不这么做的话"从历史里挑一条"还要再手动按一次粘贴。
bool SearchWindow::pasteClipToPrevious()
{
    const QString target = currentCommandTarget();
    if (!target.startsWith(QLatin1String("clip:item:")) && !target.startsWith(QLatin1String("clip:live:")))
        return false;
    if (!restoreClipboardResult(target))
        return true;
    hide();
    auto* fg = reinterpret_cast<HWND>(std::exchange(m_prevFg, WId{}));
    if (!fg || fg == reinterpret_cast<HWND>(winId()) || !IsWindow(fg))
        return true;                      // 找不到原窗口就只放回剪贴板，别乱发按键
    const DWORD fgThread = GetWindowThreadProcessId(fg, nullptr);
    const DWORD cur = GetCurrentThreadId();
    const bool attached = fgThread && fgThread != cur && AttachThreadInput(cur, fgThread, TRUE);
    SetForegroundWindow(fg);
    if (GetForegroundWindow() != fg) {
        if (attached)
            AttachThreadInput(cur, fgThread, FALSE);
        return true;
    }
    keybd_event(VK_CONTROL, 0, 0, 0);
    keybd_event('V', 0, 0, 0);
    keybd_event('V', 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
    if (attached)
        AttachThreadInput(cur, fgThread, FALSE);
    return true;
}

void SearchWindow::activateRow(int row)
{
    if (row < 0 || row >= m_list->count())
        return;
    const int idx = m_list->item(row)->data(Qt::UserRole).toInt();
    if (idx < 0 || idx >= m_results.size())
        return;
    const SearchResult r = m_results[idx];

    switch (r.kind) {
    case SearchResult::PinnedGroup:
        openGroup(r.target);
        break;
    case SearchResult::PinnedApp: {
        const auto apps = PinnedApps::load();
        auto it = std::find_if(apps.cbegin(), apps.cend(), [&r](const PinnedApp& app) {
            return app.id == r.target;
        });
        if (it == apps.cend()) {
            setStatus(QStringLiteral("固定软件已经不存在，请到设置中重新添加。"));
            break;
        }
        QString error;
        if (!PinnedApps::launch(*it, &error)) {
            setStatus(error);
            break;
        }
        hide();
        break;
    }
    case SearchResult::App: {
        const auto app = resultPinnedApp(r);
        if (PinnedApps::isSystemTarget(app)) {
            QString error;
            if (!PinnedApps::launch(app, &error)) {
                setStatus(error);
                break;
            }
            bumpUsage(r.target);
            saveUsage();
            hide();
            break;
        }
        // 键和排序那边同一口径：没有 .lnk 的应用用 target 记，别挤到同一个空键上
        bumpUsage(r.extra.isEmpty() ? r.target : r.extra);
        saveUsage();
        hide();   // 先收窗再启动：带 DDE 段的 .lnk 同步执行要等握手回调（实测 729ms）
        // 优先通过 lnk 启动（保留参数/工作目录）；异步拿不到失败回执，所以只在没有 lnk 时退到目标
        Platform::launch(r.extra.isEmpty() ? r.target : r.extra, {}, {}, true);
        break;
    }
    case SearchResult::File:
    case SearchResult::Web: {   // ShellExecute 会走默认程序/默认浏览器
        // 常用面板要按"真的打开过"排序，所以文件和书签也记使用次数（"用搜索引擎搜索…"不算书签）
        if (r.kind == SearchResult::File)
            bumpUsage(QStringLiteral("file:") + r.target);
        else if (!r.title.startsWith(QStringLiteral("用搜索引擎搜索")))
            bumpUsage(QStringLiteral("web:") + r.title);
        saveUsage();
        hide();
        Platform::launch(r.target, {}, {}, true);
        break;
    }
    case SearchResult::QuickSearch: {
        bumpUsage(QStringLiteral("quick:") + r.title);
        saveUsage();
        hide();
        if (r.extra == QLatin1String("app"))
            Platform::launch(r.target, {}, {}, true);
        else if (r.extra == QLatin1String("folder"))
            Platform::reveal(r.target);
        else
            Platform::launch(WebShortcuts::normalizeUrl(r.target), {}, {}, true);
        break;
    }
    case SearchResult::Command: {
        if (r.target == QLatin1String("file-results:more")) {
            if (m_fileLimit) {
                m_fileLimit += kFilePageSize;
                ++m_searchSeq;
                startFileSearch(halfWidth(m_input->text()).trimmed());
            } else {
                m_fileLimit = kFilePageSize;
                m_fileViewRequested = true;
                runSearch();
            }
        } else if (r.target == QLatin1String("file-results:back")) {
            leaveFileResults();
        } else if (r.target == QLatin1String("rescan")) {
            setStatus("正在重新扫描，完成后会自动刷新…");
            startScan(false, true);
        } else if (r.target.startsWith(QLatin1String("tool:"))) {
            const auto id = r.target.mid(5);
            const auto& known = PluginHost::shortcuts();
            const bool managed = std::any_of(known.cbegin(), known.cend(), [&](const auto& item) { return item.id == id; });
            if (PluginHost::isDisabled(id) || PluginHost::isRetired(id) ||
                (managed && !PluginHost::shortcutAvailable(id))) {
                runSearch();
                break;
            }
            hide();
            openTool(id, r.extra);
        } else if (r.target.startsWith(QLatin1String("clip:"))) {
            const auto alias = HotaruNativeHost::clipboardSearchAlias();
            if (alias.isEmpty()) {
                runSearch();
                break;
            }
            if (r.target == QLatin1String("clip:more") &&
                halfWidth(m_input->text()).trimmed().compare(alias, Qt::CaseInsensitive) == 0) {
                m_clipHistoryAlias = alias;
                m_clipHistoryLimit = 30;
                m_input->setPlaceholderText(QStringLiteral("筛选历史：文本、本机、局域网"));
                m_input->clear();
                m_input->setFocus();
                runSearch();
            } else if (r.target == QLatin1String("clip:next") && m_clipHistoryAlias == alias) {
                m_clipHistoryLimit = qMin(ClipboardStore::kMaxItems, m_clipHistoryLimit + 30);
                runSearch();
            } else if (restoreClipboardResult(r.target)) {
                hide();
            }
        }
        break;
    }
    case SearchResult::NativePeer: {
        if (!HotaruNativeHost::enabled(QStringLiteral("lan-files"))) {
            runSearch();
            break;
        }
        const QByteArray peerId = QByteArray::fromBase64(r.target.toLatin1());
        if (peerId.isEmpty()) {
            setStatus(QStringLiteral("设备标识无效，无法发送文件。"));
            break;
        }
        const auto peers = HotaruNativeHost::peers(kHotaruFeatureFiles);
        if (std::none_of(peers.cbegin(), peers.cend(), [&](const HotaruNativePeer& peer) { return peer.id == peerId; })) {
            runSearch();
            setStatus(QStringLiteral("目标设备已离线或关闭文件分享"));
            break;
        }
        hide();
        openNativePlugin(QLatin1String(kHotaruLanFilesId), peerId);
        break;
    }
    case SearchResult::Info:
        break;
    }
}

// ---------- 扫描 ----------

void SearchWindow::startScan(bool quiet, bool forceDeep, bool sequential)
{
    if (!m_scanning.testAndSetRelaxed(0, 1)) {
        if (forceDeep)
            FileIndexer::instance().reindexAsync(true);
        return;
    }
    auto future = QtConcurrent::run([]() -> QVector<AppEntry> {
        const auto list = AppScanner::scan();
        AppScanner::saveIndex(list);
        return list;
    });
    auto* watcher = new QFutureWatcher<QVector<AppEntry>>(this);
    connect(watcher, &QFutureWatcher<QVector<AppEntry>>::finished, this, [this, watcher, quiet, sequential, forceDeep] {
        m_apps = SysTools::mergeApps(watcher->result());
        watcher->deleteLater();
        m_scanning.storeRelaxed(0);
        Utils::log(QString("scan finished: %1 apps").arg(m_apps.size()));
        watchAppDirs();     // 安装器常新建子目录，扫完补挂一次监视
        if (sequential)
            FileIndexer::instance().reindexAsync(forceDeep);
        if (!quiet) {
            setStatus(QString("扫描完成：应用 %1 · 文件索引进行中…").arg(m_apps.size()));
            runSearch();
        }
    });
    watcher->setFuture(future);
    if (!sequential)
        FileIndexer::instance().reindexAsync(forceDeep);
    if (!quiet)
        setStatus("正在扫描桌面与开始菜单…");
}

// ---------- 使用统计 ----------

void SearchWindow::loadUsage()
{
    QFile f(Utils::dataDir() + "/usage.json");
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = o.begin(); it != o.end(); ++it) {
        // 那个空键是旧版本的记账口径留下的（所有没有 .lnk 的应用共用 ""，这台机器涨到 43 次），
        // 已经没法归属到具体哪个应用，读的时候丢掉 —— 留着它，QQEX 这种就会一直压在 QQ 前面。
        if (it.key().isEmpty())
            continue;
        m_usage.insert(it.key(), it.value().toInt());
    }
}

void SearchWindow::saveUsage()
{
    QJsonObject o;
    for (auto it = m_usage.begin(); it != m_usage.end(); ++it)
        o.insert(it.key(), it.value());
    QSaveFile f(Utils::dataDir() + "/usage.json");
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
        f.commit();
    }
}

void SearchWindow::bumpUsage(const QString& lnkPath)
{
    m_usage[lnkPath] = m_usage.value(lnkPath, 0) + 1;
}

// ---------- 右键菜单 ----------

void SearchWindow::openContextMenu(const QPoint& globalPos)
{
    auto* hit=m_list->itemAt(m_list->viewport()->mapFromGlobal(globalPos));
    if (!hit) return;
    m_list->setCurrentItem(hit);
    const int idx=hit->data(Qt::UserRole).toInt();
    if (idx<0 || idx>=m_results.size()) return;
    const SearchResult r=m_results[idx];
    if (r.kind==SearchResult::PinnedApp || r.kind==SearchResult::PinnedGroup) {
        pinnedMenu(r.target,globalPos);
        return;
    }
    m_menu = new QMenu(this);
    m_menu->setAttribute(Qt::WA_DeleteOnClose);
    Theme::bindLauncherMenu(m_menu);
    connect(m_menu, &QMenu::aboutToHide, this, [this] {
        m_menu = nullptr;
        if (!isActiveWindow())
            hide();
    });

    if (r.kind == SearchResult::QuickSearch) {
        m_menu->addAction(QStringLiteral("打开目标"), this, [this, r] {
            hide();
            if (r.extra == QLatin1String("folder")) Platform::reveal(r.target);
            else if (r.extra == QLatin1String("app")) Platform::launch(r.target, {}, {}, true);
            else Platform::launch(WebShortcuts::normalizeUrl(r.target), {}, {}, true);
        });
        m_menu->addAction(QStringLiteral("编辑快捷搜索"), this, [this, r] {
            openSettings();
            if (auto* dlg = qobject_cast<SettingsDialog*>(m_settingsDlg.data()))
                dlg->editQuickSearch(r.title);
        });
        m_menu->addAction(QStringLiteral("删除快捷搜索"), this, [this, r] {
            auto entries = WebShortcuts::loadWebs();
            for (int i = entries.size() - 1; i >= 0; --i)
                if (entries[i].name == r.title) entries.removeAt(i);
            WebShortcuts::saveWebs(entries);
            runSearch();
        });
    }

    if (canPinResult(r)) {
        const bool exists=PinnedApps::isPinned(resultPinnedApp(r));
        m_menu->addAction(glyphIcon(exists ? ActionGlyph::Check : ActionGlyph::Pin),
            exists ? QStringLiteral("已固定") : QStringLiteral("固定到面板"), this,
            [this, idx]{resultAction(idx, true);})->setEnabled(!exists);
    }
    if (r.kind == SearchResult::App) {
        const auto app = resultPinnedApp(r);
        const QString launchTarget = r.extra.isEmpty() ? r.target : r.extra;
        const QString where = QFileInfo::exists(r.target)?r.target:PinnedApps::revealTarget(app);
        if (PinnedApps::canRunAdmin(app)) m_menu->addAction(r.systemId == QLatin1String("hosts")
                ? QStringLiteral("以管理员身份编辑 Hosts") : QStringLiteral("以管理员身份启动"), this, [this, app, launchTarget] {
            QString error;
            if (!PinnedApps::launchAdmin(app, &error)) {
                setStatus(error);
                return;
            }
            bumpUsage(launchTarget);
            saveUsage();
            hide();
        });
        m_menu->addSeparator();
        const auto label = PinnedApps::revealLabel(app);
        if (!label.isEmpty())
            m_menu->addAction(glyphIcon(ActionGlyph::Locate), label, this, [app, where] {
                if (PinnedApps::isSystemTarget(app)) PinnedApps::reveal(app);
                else Platform::reveal(where);
            });
        if (!where.isEmpty()) m_menu->addAction(QStringLiteral("复制路径"), this, [where] {
            QGuiApplication::clipboard()->setText(QDir::toNativeSeparators(where));
        });
    } else if (r.kind == SearchResult::File) {
        const QString ext = QFileInfo(r.target).suffix().toLower();
        if (ext == QLatin1String("exe") || ext == QLatin1String("bat") || ext == QLatin1String("cmd")) {
            m_menu->addAction(QStringLiteral("以管理员身份启动"), this, [this, t = r.target] {
                bumpUsage(QStringLiteral("file:") + t);
                saveUsage();
                hide();
                Platform::launchAsAdmin(t);
            });
            m_menu->addSeparator();
        }
        m_menu->addAction(glyphIcon(ActionGlyph::Locate), QStringLiteral("打开所在文件夹"), this, [t = r.target] {
            Platform::reveal(t);
        });
        m_menu->addAction(QStringLiteral("复制路径"), this, [t = r.target] {
            QGuiApplication::clipboard()->setText(QDir::toNativeSeparators(t));
        });
    }

    const QString mainFile = (r.kind == SearchResult::App)
        ? (r.target.isEmpty() ? r.extra : r.target) : r.target;
    if ((r.kind == SearchResult::App || r.kind == SearchResult::File)
        && QFileInfo(mainFile).isFile()) {
        m_menu->addSeparator();
        m_menu->addAction(QStringLiteral("解除占用"), this, [this, mainFile] {
            const auto locks = FileTools::findLocks(mainFile);
            if (locks.isEmpty()) {
                QMessageBox::information(this, QStringLiteral("萤 Hotaru"), QStringLiteral("没有发现占用该文件的进程。"));
                return;
            }
            QStringList names;
            for (const auto& l : locks)
                names.append(QStringLiteral("%1 (pid %2)").arg(l.name).arg(l.pid));
            if (QMessageBox::question(this, QStringLiteral("解除占用"),
                    QStringLiteral("以下进程正在占用：\n%1\n结束它们？").arg(names.join(QStringLiteral("\n"))))
                == QMessageBox::Yes) {
                const QString msg = FileTools::unlock(mainFile);
                msg.isEmpty()
                    ? QMessageBox::information(this, QStringLiteral("萤 Hotaru"), QStringLiteral("已全部结束。"))
                    : QMessageBox::warning(this, QStringLiteral("萤 Hotaru"), msg);
            }
        });
        m_menu->addAction(QStringLiteral("文件粉碎"), this, [this, mainFile] {
            if (QMessageBox::warning(this, QStringLiteral("文件粉碎"),
                    QStringLiteral("将对文件进行三轮覆写并永久删除（不可恢复）：\n%1\n确定？")
                        .arg(QDir::toNativeSeparators(mainFile)),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
                return;
            const QString err = FileTools::shred(mainFile);
            err.isEmpty()
                ? QMessageBox::information(this, QStringLiteral("萤 Hotaru"), QStringLiteral("文件已粉碎。"))
                : QMessageBox::warning(this, QStringLiteral("萤 Hotaru"), err);
        });
    }
    if (m_menu->isEmpty())
        m_menu->addAction("(无可用操作)")->setEnabled(false);
    m_menu->popup(globalPos);
}
