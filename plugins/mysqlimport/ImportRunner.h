// 导入执行接口。允许面板和临时验证程序共用，不依赖任何 QWidget 或宿主内部类。
#pragma once

#include "DumpPlan.h"

#include <QHash>
#include <QSet>

namespace mysqlimport {

/// 客户端与目标库设置。密码只随当前任务存于内存，从子进程的环境传给 mysql。
struct Connection
{
    QString client;
    QString host;
    int port = 3306;
    QString schema;
    QString user;
    QString password;
    int workers = 8;
};

/// 在目标库中发现的对象，用于明确报告冲突及检查替换限制。
struct Catalog
{
    QString version;
    QString error;
    bool foldTableNames = false;
    QHash<QString, QString> tables;
    QSet<QString> protectedTables;
    QSet<QString> objects;
    QString tableKey(const QString &name) const;
    QString objectKey(ObjectType type, const QString &name) const;
};

/// 单项执行状态。已核验发布的项在重试时跳过，避免二次写入。
enum class State { Pending, Running, Done, Kept, Failed, Stopped };

/// 表进度以读过的文件字节和解析行数显示，Done 表示数据库行数已经核验。
struct Item
{
    State state = State::Pending;
    qint64 bytes = 0;
    qint64 rows = 0;
    QString detail;
};

using ItemProgress = std::function<void(int, const Item &)>;

/// 通过客户端查询目标目录，验证目标是 MySQL 8 或更新版，失败时不执行写入。
Catalog inspectDatabase(const Connection &connection, const std::atomic_bool &cancel);

/// 重读目标目录后并发导入实体表，再导入例程、视图、触发器和禁用状态的事件。
/// 回调索引先是 plan.tables，随后是 plan.objects；回调可能从不同工作线程到达。
QString importDump(const Plan &plan, const Connection &connection, const QSet<QString> &replaceTables,
                   const QVector<Item> &previous, const std::atomic_bool &cancel,
                   const ItemProgress &progress);

} // namespace mysqlimport
