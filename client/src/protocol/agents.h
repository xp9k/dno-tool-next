#pragma once

#include <QString>

namespace dno::protocol {
inline const QString AgentDeadlineIssue = QStringLiteral("deadline_issue");
inline const QString AgentClockSkew = QStringLiteral("clock_skew");
inline const QString AgentDeadlineExpired = QStringLiteral("expired");
inline const QString AgentUpdateTask = QStringLiteral("system:agent-update");
}
