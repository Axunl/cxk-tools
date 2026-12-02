// MySQL 转储计划。扫描器只保留表结构和数据字节范围，行数据按需从原文件读取。
#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVector>
#include <atomic>
#include <functional>

namespace mysqlimport {

/// 文件快照用于在开始导入和发布表前检查分析结果是否过期。
struct FileStamp
{
    QString path;
    qint64 size = 0;
    QDateTime modified;
    bool matches() const;
};

/// 以半开区间表示一段连续的 INSERT，偏移基于文件原始字节。
struct Range
{
    qint64 begin = 0;
    qint64 end = 0;
};

/// 一个实体表的独立任务，ddlSuffix 从表名后开始，便于替换为暂存表名。
struct Table
{
    QString name;
    QByteArray ddlSuffix;
    QVector<Range> ranges;
    qint64 bytes = 0;
    qint64 rows = 0;
    QString problem;
};

/// 在数据写完后创建的对象类型，顺序也用于依赖较少的对象优先恢复。
enum class ObjectType { Function, Procedure, View, Trigger, Event };

/// 对象只保存合法的 CREATE；缺定义时保留名称和可见的失败原因。
struct Object
{
    ObjectType type;
    QString name;
    QByteArray ddl;
    QString problem;
};

/// 分析结果和不可执行原因。缺少某个对象定义只阻塞该对象。
struct Plan
{
    FileStamp dump;
    FileStamp supplement;
    QVector<Table> tables;
    QVector<Object> objects;
    QByteArray timeZone;
    QStringList notes;
    QString error;
    qint64 rows = 0;
    qint64 dataBytes = 0;
};

/// 将标识符按 MySQL 规则引用，调用方可以独立拼接数据库名和表名。
QByteArray quoteIdentifier(const QString &name);
QString objectTypeName(ObjectType type);

/// 分析 UTF-8 转储文件和可选 DDL 补充文件；遇到范围外语句时整份计划不可执行。
Plan analyzeDump(const QString &path, const QString &supplement,
                 const std::atomic_bool &cancel,
                 const std::function<void(qint64, qint64)> &progress = {});

/// 重新读取一张表的数据，合并前缀相同的 INSERT，每段事务按写入字节控制大小。
/// 发射回调返回 false 或取消时中止，返回的原因可用于诊断文件变化和数据格式。
QString streamInserts(const FileStamp &dump, const Table &table, const QString &stage,
                      const std::atomic_bool &cancel,
                      const std::function<bool(const QByteArray &)> &emitSql,
                      const std::function<void(qint64, qint64)> &progress);

} // namespace mysqlimport
