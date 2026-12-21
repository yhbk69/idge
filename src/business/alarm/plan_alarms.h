#pragma once
#include <QString>

// -1 表示数据库不可用、尚在写入或写入失败。只有明确的 0 才能进入销点。
int unresolvedPlanAlarms(const QString &taskId);
