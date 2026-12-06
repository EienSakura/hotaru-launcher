#pragma once

#include <QString>
#include <optional>

namespace CrashDiagnostics {

inline constexpr char noImeFlag[] = "--no-ime";

bool disableImeForProcess();
int selftest();

// 仅由成功建立常驻通道的实例创建标记。析构顺序须晚于 QApplication。
class ResidentRun {
public:
    ResidentRun() = default;
    ResidentRun(const ResidentRun&) = delete;
    ResidentRun& operator=(const ResidentRun&) = delete;
    ~ResidentRun();

    void begin(const QString& instanceKey, bool noImeRequested, bool noImeEnabled);
    void setExitCode(int code) { m_exitCode = code; }

private:
    QString m_marker;
    QString m_identity;
    std::optional<int> m_exitCode;
};

} // namespace CrashDiagnostics
