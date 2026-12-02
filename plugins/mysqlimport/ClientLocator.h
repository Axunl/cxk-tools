// 为导入面板和执行器提供统一的 MySQL 客户端查找规则。
#pragma once

#include <QString>

namespace mysqlimport {

/// 保留显式指定的程序。留空时查找本机客户端，找不到则返回空字符串。
QString resolveClient(const QString &preferred = {});

} // namespace mysqlimport
