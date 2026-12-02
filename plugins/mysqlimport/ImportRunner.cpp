// 使用系统 mysql 客户端执行导入。进程启动、批量写入和数据库结果均在后台处理。
#include "ImportRunner.h"

#include "ClientLocator.h"

#include <QDir>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <thread>
#include <vector>

namespace mysqlimport {
namespace {

constexpr int IoTickMs = 80;
constexpr int SmallCommandMs = 45000;
constexpr qsizetype PipeHighWater = 4 * 1024 * 1024;
constexpr qsizetype OutputLimit = 8 * 1024 * 1024;
const std::atomic_bool NeverCancel{false};
const auto MissingClient = QStringLiteral("找不到 MySQL 客户端，请选择 mysql 程序");

/// 子进程结果。输出只用于计数和目录标记，错误优先保留 MySQL 的错误码。
struct Reply
{
    QByteArray output;
    QString error;
    int mysqlError = 0;
    bool ok() const { return error.isEmpty(); }
};

/// 每次只向客户端提交本工具生成的语句，通过背压限制 stdin 队列上限。
class Client
{
public:
    Client(const Connection &connection, const std::atomic_bool &cancel)
        : m_cancel(cancel)
    {
        const QString program = resolveClient(connection.client);
        if (program.isEmpty()) {
            m_error = MissingClient;
            return;
        }
        if (cancel.load()) {
            m_error = QStringLiteral("已停止");
            return;
        }
        // 命令行参数和日志里不放密码，mysql 的用户选项文件也不能覆盖所选目标或开启 --force。
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.remove(QStringLiteral("MYSQL_PWD"));
        env.insert(QStringLiteral("MYSQL_TEST_LOGIN_FILE"),
            QDir::temp().filePath(QStringLiteral("cxk-mysql-%1").arg(QUuid::createUuid().toString(QUuid::Id128))));
        if (!connection.password.isEmpty()) env.insert(QStringLiteral("MYSQL_PWD"), connection.password);
        m_proc.setProcessEnvironment(env);
        m_proc.setProgram(program);
        m_proc.setArguments({QStringLiteral("--no-defaults"),
            QStringLiteral("--protocol=TCP"), QStringLiteral("--connect-timeout=8"),
            QStringLiteral("--batch"), QStringLiteral("--raw"), QStringLiteral("--skip-column-names"),
            QStringLiteral("--skip-force"), QStringLiteral("--binary-mode"), QStringLiteral("--local-infile=0"),
            QStringLiteral("--default-character-set=utf8mb4"), QStringLiteral("--max-allowed-packet=256M"),
            QStringLiteral("--host=") + connection.host, QStringLiteral("--port=") + QString::number(connection.port),
            QStringLiteral("--user=") + connection.user, QStringLiteral("--database=") + connection.schema});
        m_proc.start();
        if (!m_proc.waitForStarted(8000)) m_error = m_proc.errorString();
    }

    ~Client()
    {
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.kill();
            m_proc.waitForFinished(3000);
        }
    }

    // 返回 false 表示取消、客户端退出或输出超限，调用方仍用 finish() 获取服务端诊断。
    bool send(const QByteArray &sql)
    {
        if (!m_error.isEmpty() || m_cancel.load()) return false;
        for (qsizetype i = 0; i < sql.size();) {
            if (m_cancel.load()) return false;
            drain();
            if (!m_error.isEmpty() || m_proc.state() == QProcess::NotRunning) return false;
            if (m_proc.bytesToWrite() >= PipeHighWater) {
                m_proc.waitForBytesWritten(IoTickMs);
                continue;
            }
            const qint64 written = m_proc.write(sql.constData() + i, qMin(PipeHighWater, sql.size() - i));
            if (written <= 0) return false;
            i += written;
        }
        return true;
    }

    // timeLimit 小于等于零表示等待数据库完成；仍按固定周期检查取消和读取输出。
    Reply finish(int timeLimit)
    {
        QElapsedTimer timer;
        timer.start();
        m_proc.closeWriteChannel();
        while (m_proc.state() != QProcess::NotRunning && m_error.isEmpty() && !m_cancel.load()) {
            if (timeLimit > 0 && timer.elapsed() >= timeLimit) {
                m_error = QStringLiteral("MySQL 客户端等待超时");
                break;
            }
            m_proc.waitForFinished(IoTickMs);
            drain();
        }
        if (m_cancel.load() && m_proc.state() != QProcess::NotRunning) m_error = QStringLiteral("已停止");
        if (m_proc.state() != QProcess::NotRunning) {
            m_proc.kill();
            m_proc.waitForFinished(3000);
        }
        drain();
        const QString diagnostics = QString::fromUtf8(m_stderr);
        static const QRegularExpression errorLine(QStringLiteral(R"((?:^|\n)ERROR\s+(\d+)[^\r\n]*)"));
        const auto matched = errorLine.match(diagnostics);
        const int code = matched.hasMatch() ? matched.captured(1).toInt() : 0;
        if (m_error.isEmpty() && (m_proc.exitStatus() != QProcess::NormalExit || m_proc.exitCode() != 0 || code)) {
            m_error = matched.hasMatch() ? matched.captured(0).trimmed().left(450) : diagnostics.trimmed().left(450);
            if (m_error.isEmpty()) m_error = QStringLiteral("MySQL 客户端退出，状态 %1").arg(m_proc.exitCode());
        }
        return {m_stdout, m_error, code};
    }

private:
    // 不累计服务端大型输出，避免把 SELECT 或异常消息意外变成整库内存副本。
    void drain()
    {
        const auto out = m_proc.readAllStandardOutput();
        const auto err = m_proc.readAllStandardError();
        if (m_stdout.size() + out.size() > OutputLimit || m_stderr.size() + err.size() > OutputLimit) {
            m_error = QStringLiteral("MySQL 客户端输出超过上限");
            return;
        }
        m_stdout += out;
        m_stderr += err;
    }

    QProcess m_proc;
    const std::atomic_bool &m_cancel;
    QByteArray m_stdout;
    QByteArray m_stderr;
    QString m_error;
};

// 会话配置仅用于本次连接。锁等待有上限，停止或关闭面板可以回收客户端。
QByteArray sessionSetup(const Plan &plan)
{
    QByteArray sql = "SET SESSION lock_wait_timeout=8, innodb_lock_wait_timeout=8;\n"
                     "SET SESSION sql_mode='ANSI_QUOTES,NO_AUTO_VALUE_ON_ZERO,STRICT_TRANS_TABLES,NO_ENGINE_SUBSTITUTION';\n"
                     "SET SESSION default_storage_engine=InnoDB;\n";
    if (!plan.timeZone.isEmpty()) sql += "SET SESSION time_zone=" + plan.timeZone + ";\n";
    return sql;
}

Reply runSql(const Connection &connection, const QByteArray &sql,
             const std::atomic_bool &cancel, int timeout = SmallCommandMs)
{
    Client client(connection, cancel);
    client.send(sql);
    return client.finish(timeout);
}

QByteArray quoteHexString(const QString &value)
{
    // 十六进制文字不会被不同的 SQL_MODE 按反斜杠或引号重新解释。
    return "CONVERT(X'" + value.toUtf8().toHex() + "' USING utf8mb4)";
}

QStringList outputLines(const Reply &reply)
{
    return QString::fromUtf8(reply.output).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

// 只将已经有证据表明属于本任务的暂存表或备份表用于清理。
QString dropOwned(const Connection &connection, const QByteArray &setup, const QString &name)
{
    const auto result = runSql(connection, setup + "DROP TABLE " + quoteIdentifier(name) + ";\n", NeverCancel);
    return result.ok() ? QString() : QStringLiteral("；未能清理 %1，%2").arg(name, result.error);
}

/// 执行结果区分可重试锁冲突与已发布但清理失败，后者不能再导入一次。
struct TableResult
{
    Item item;
    bool retry = false;
};

// 同名表通过原子 RENAME 切换名称。替换只用于无物理关系、无触发器的普通 InnoDB 表。
TableResult loadTable(const Plan &plan, const Table &table, int index, const Connection &connection,
                      bool replace, const std::atomic_bool &cancel, const ItemProgress &progress)
{
    const QString nonce = QUuid::createUuid().toString(QUuid::Id128).left(16);
    const QString stage = QStringLiteral("_cxki_%1_%2").arg(nonce).arg(index);
    const QString old = stage + QStringLiteral("_old");
    const QByteArray setup = sessionSetup(plan);
    const QByteArray stageId = quoteIdentifier(stage);
    const QByteArray tableId = quoteIdentifier(table.name);
    const auto failure = [&](const Reply &reply, QString context, bool owned) {
        if (owned) context += dropOwned(connection, setup, stage);
        const State state = cancel.load() ? State::Stopped : State::Failed;
        return TableResult{{state, 0, 0, context}, reply.mysqlError == 1205 || reply.mysqlError == 1213};
    };
    progress(index, {State::Running, 0, 0, QStringLiteral("创建暂存表")});
    if (cancel.load()) return {{State::Stopped, 0, 0, {}}, false};
    const auto created = runSql(connection, setup + "CREATE TABLE " + stageId + table.ddlSuffix + ";\n", NeverCancel);
    if (!created.ok()) {
        // 未收到 CREATE 成功返回时不删除任何同名表。若连接中断，可据此核对暂存表。
        return failure(created, QStringLiteral("建表失败（%1）  %2").arg(stage, created.error), false);
    }
    Reply dataReply;
    QString streamError;
    if (cancel.load()) return failure({}, QStringLiteral("已停止"), true);
    {
        Client data(connection, cancel);
        if (data.send(setup + "SET SESSION autocommit=0;\n"))
            streamError = streamInserts(plan.dump, table, stage, cancel,
                [&data](const QByteArray &sql) { return data.send(sql); },
                [&](qint64 bytes, qint64 rows) {
                    progress(index, {State::Running, bytes, rows, QStringLiteral("写入暂存表")});
                });
        else
            streamError = QStringLiteral("MySQL 客户端未接收数据");
        if (streamError.isEmpty()) {
            progress(index, {State::Running, table.bytes, table.rows, QStringLiteral("核对行数")});
            if (!data.send("SELECT CONCAT('CXK_ROWS=',COUNT(*)) FROM " + stageId + ";\n"))
                streamError = QStringLiteral("无法发送行数校验");
        }
        dataReply = data.finish(0);
    }
    if (!dataReply.ok() || !streamError.isEmpty() || cancel.load()) {
        // INSERT 的服务端错误可能包含用户数据，只显示错误号和表状态。
        const QString detail = dataReply.mysqlError ? QStringLiteral("MySQL 错误 %1").arg(dataReply.mysqlError)
            : (!streamError.isEmpty() ? streamError : dataReply.error);
        return failure(dataReply, detail, true);
    }
    bool counted = false;
    qint64 rows = 0;
    for (const auto &line : outputLines(dataReply)) {
        if (line.startsWith(QStringLiteral("CXK_ROWS="))) rows = line.sliced(9).trimmed().toLongLong(&counted);
    }
    if (!counted || rows != table.rows) {
        return failure({}, QStringLiteral("行数不一致，计划 %1 行，MySQL 返回 %2")
            .arg(table.rows).arg(counted ? QString::number(rows) : QStringLiteral("无校验结果")), true);
    }
    if (!plan.dump.matches() || !plan.supplement.matches() || cancel.load())
        return failure({}, QStringLiteral("SQL 文件已变化或任务已停止"), true);

    QByteArray rename = "RENAME TABLE " + stageId + " TO " + tableId;
    if (replace) {
        // 发布前重新检查所有者库内外可见的物理外键与触发器，避免把使用中的表换成旧备份名。
        const auto catalog = inspectDatabase(connection, cancel);
        const auto key = catalog.tableKey(table.name);
        if (!catalog.error.isEmpty() || catalog.tables.value(key) != QStringLiteral("InnoDB") ||
            catalog.protectedTables.contains(key)) {
            return failure({}, QStringLiteral("目标同名表已变化或含物理外键、触发器"), true);
        }
        rename = "RENAME TABLE " + tableId + " TO " + quoteIdentifier(old) + ", " + stageId + " TO " + tableId;
    }
    progress(index, {State::Running, table.bytes, table.rows, QStringLiteral("发布到目标库")});
    if (cancel.load()) return failure({}, QStringLiteral("已停止"), true);
    const auto published = runSql(connection, setup + rename + ";\n", NeverCancel);
    if (!published.ok()) {
        // MySQL 错误表示 RENAME 未发生。连接丢失时保留现状，让用户按两个名称核对原子操作结果。
        return failure(published, QStringLiteral("发布失败（暂存名 %1）  %2").arg(stage, published.error),
                       published.mysqlError != 0 && published.mysqlError != 2006 && published.mysqlError != 2013);
    }
    QString detail = QStringLiteral("已核对并发布");
    if (replace) detail += dropOwned(connection, setup, old);
    return {{State::Done, table.bytes, rows, detail}, false};
}

// 使用单独的客户端终止符把完整存储程序送给服务端；终止符不来自 SQL 文件。
Reply createObject(const Object &object, const Plan &plan, const Connection &connection,
                   const std::atomic_bool &cancel)
{
    QByteArray delimiter;
    // mysql CLI 的终止符缓冲区只容纳 15 字节，较长会被截断并误执行剩余字符。
    do { delimiter = "//cxk" + QUuid::createUuid().toString(QUuid::Id128).left(8).toLatin1(); }
    while (object.ddl.contains(delimiter));
    QByteArray sql = sessionSetup(plan) + "DELIMITER " + delimiter + '\n' + object.ddl + '\n' + delimiter + '\n';
    return runSql(connection, sql, cancel);
}

bool alreadyHandled(const QVector<Item> &previous, int i)
{
    return i < previous.size() && (previous[i].state == State::Done || previous[i].state == State::Kept);
}

// 依赖关系可能不遵循导出文件顺序，视图失败项在有成功项的情况下多跑一轮。
void createObjects(const Plan &plan, const Connection &connection, Catalog target,
                   const QVector<Item> &previous, const std::atomic_bool &cancel, const ItemProgress &progress)
{
    const int tableCount = int(plan.tables.size());
    for (ObjectType type : {ObjectType::Function, ObjectType::Procedure, ObjectType::View, ObjectType::Trigger, ObjectType::Event}) {
        QVector<int> pending;
        for (int i = 0; i < plan.objects.size(); ++i) {
            const auto &o = plan.objects[i];
            const int row = tableCount + i;
            if (o.type != type || alreadyHandled(previous, row)) continue;
            if (!o.problem.isEmpty()) progress(row, {State::Failed, 0, 0, o.problem});
            else if (target.objects.contains(target.objectKey(type, o.name)))
                progress(row, {State::Kept, 0, 0, QStringLiteral("保留目标库中的同名对象")});
            else pending.append(i);
        }
        while (!pending.isEmpty() && !cancel.load()) {
            QVector<int> retry;
            bool advanced = false;
            for (const int i : pending) {
                if (cancel.load()) break;
                const auto &object = plan.objects[i];
                const int row = tableCount + i;
                progress(row, {State::Running, 0, 0, QStringLiteral("创建对象")});
                auto result = createObject(object, plan, connection, cancel);
                if (result.ok() && type == ObjectType::Event) {
                    const auto status = runSql(connection, "SELECT STATUS FROM information_schema.EVENTS WHERE EVENT_SCHEMA=DATABASE() AND EVENT_NAME=" +
                        quoteHexString(object.name) + ";\n", cancel);
                    if (!status.ok() || status.output.trimmed() != "DISABLED") {
                        result.error = QStringLiteral("MySQL 未保留该事件的禁用定义，可能是计划已过期");
                    }
                }
                if (result.ok()) {
                    advanced = true;
                    progress(row, {State::Done, 0, 0, type == ObjectType::Event ? QStringLiteral("已创建（禁用）") : QStringLiteral("已创建")});
                } else {
                    progress(row, {cancel.load() ? State::Stopped : State::Failed, 0, 0, result.error});
                    if (type == ObjectType::View) retry.append(i);
                }
            }
            if (!advanced) break;
            pending = std::move(retry);
        }
    }
}

} // namespace

QString Catalog::tableKey(const QString &name) const
{
    return foldTableNames ? name.toLower() : name;
}

QString Catalog::objectKey(ObjectType type, const QString &name) const
{
    return objectTypeName(type) + QLatin1Char(':') +
           (type == ObjectType::View || type == ObjectType::Trigger ? tableKey(name) : name.toCaseFolded());
}

Catalog inspectDatabase(const Connection &connection, const std::atomic_bool &cancel)
{
    Catalog catalog;
    const auto reply = runSql(connection,
        "SELECT 'V', @@version, @@lower_case_table_names;\n"
        "SELECT 'T', HEX(TABLE_NAME), COALESCE(ENGINE,''), TABLE_TYPE FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE();\n"
        "SELECT 'O', ROUTINE_TYPE, HEX(ROUTINE_NAME) FROM information_schema.ROUTINES WHERE ROUTINE_SCHEMA=DATABASE();\n"
        "SELECT 'O','EVENT',HEX(EVENT_NAME) FROM information_schema.EVENTS WHERE EVENT_SCHEMA=DATABASE();\n"
        "SELECT 'O','TRIGGER',HEX(TRIGGER_NAME) FROM information_schema.TRIGGERS WHERE TRIGGER_SCHEMA=DATABASE();\n"
        "SELECT 'P', HEX(EVENT_OBJECT_TABLE) FROM information_schema.TRIGGERS WHERE EVENT_OBJECT_SCHEMA=DATABASE();\n"
        "SELECT 'P', HEX(TABLE_NAME) FROM information_schema.REFERENTIAL_CONSTRAINTS WHERE CONSTRAINT_SCHEMA=DATABASE()\n"
        " UNION SELECT 'P',HEX(REFERENCED_TABLE_NAME) FROM information_schema.KEY_COLUMN_USAGE\n"
        " WHERE REFERENCED_TABLE_SCHEMA=DATABASE() AND REFERENCED_TABLE_NAME IS NOT NULL;\n", cancel);
    if (!reply.ok()) { catalog.error = reply.error; return catalog; }
    for (const auto &line : outputLines(reply)) {
        const auto fields = line.trimmed().split(QLatin1Char('\t'));
        const auto decode = [&fields](qsizetype pos) { return QString::fromUtf8(QByteArray::fromHex(fields[pos].toLatin1())); };
        if (fields.size() == 3 && fields[0] == QStringLiteral("V")) {
            catalog.version = fields[1];
            catalog.foldTableNames = fields[2] != QStringLiteral("0");
        } else if (fields.size() == 4 && fields[0] == QStringLiteral("T")) {
            const auto name = decode(1);
            if (fields[3] == QStringLiteral("VIEW")) {
                catalog.tables.insert(catalog.tableKey(name), QStringLiteral("VIEW"));
                catalog.objects.insert(catalog.objectKey(ObjectType::View, name));
            } else catalog.tables.insert(catalog.tableKey(name), fields[2]);
        } else if (fields.size() == 3 && fields[0] == QStringLiteral("O")) {
            for (const auto type : {ObjectType::Function,ObjectType::Procedure,ObjectType::Trigger,ObjectType::Event}) {
                if (fields[1] == objectTypeName(type)) catalog.objects.insert(catalog.objectKey(type, decode(2)));
            }
        } else if (fields.size() == 2 && fields[0] == QStringLiteral("P")) {
            catalog.protectedTables.insert(catalog.tableKey(decode(1)));
        }
    }
    const int major = catalog.version.section(QLatin1Char('.'), 0, 0).toInt();
    if (major < 8 || catalog.version.contains(QStringLiteral("MariaDB"), Qt::CaseInsensitive))
        catalog.error = QStringLiteral("目标需使用 MySQL 8 或更新版，检测到 %1").arg(catalog.version);
    return catalog;
}

QString importDump(const Plan &plan, const Connection &options, const QSet<QString> &replaceTables,
                   const QVector<Item> &previous, const std::atomic_bool &cancel, const ItemProgress &progress)
{
    if (!plan.error.isEmpty()) return plan.error;
    if (!plan.dump.matches() || !plan.supplement.matches()) return QStringLiteral("SQL 文件发生变化，请重新分析");
    // 整个导入共用一个已解析的程序路径，避免并发工作线程反复查询系统安装位置。
    Connection connection = options;
    connection.client = resolveClient(options.client);
    if (connection.client.isEmpty()) return MissingClient;
    const auto catalog = inspectDatabase(connection, cancel);
    if (!catalog.error.isEmpty()) return catalog.error;
    QHash<QString,int> occurrences;
    for (const auto &table : plan.tables) ++occurrences[catalog.tableKey(table.name)];
    QVector<int> jobs;
    for (int i = 0; i < plan.tables.size(); ++i) {
        if (alreadyHandled(previous, i)) continue;
        const auto &table = plan.tables[i];
        const auto key = catalog.tableKey(table.name);
        if (!table.problem.isEmpty()) progress(i, {State::Failed, 0, 0, table.problem});
        else if (occurrences.value(key) > 1) progress(i, {State::Failed, 0, 0, QStringLiteral("目标库名称规则下存在同名表")});
        else if (catalog.tables.contains(key) && !replaceTables.contains(table.name))
            progress(i, {State::Kept, 0, 0, QStringLiteral("保留已有表")});
        else if (catalog.tables.contains(key) && (catalog.tables.value(key) != QStringLiteral("InnoDB") || catalog.protectedTables.contains(key)))
            progress(i, {State::Failed, 0, 0, QStringLiteral("已有对象类型或物理依赖不允许替换")});
        else jobs.append(i);
    }
    std::stable_sort(jobs.begin(), jobs.end(), [&](int a, int b) { return plan.tables[a].bytes > plan.tables[b].bytes; });
    const int *indices = jobs.constData();
    std::atomic<int> next{0};
    const auto worker = [&] {
        while (!cancel.load(std::memory_order_relaxed)) {
            const int cursor = next.fetch_add(1);
            if (cursor >= jobs.size()) break;
            const int i = indices[cursor];
            const auto &table = plan.tables[i];
            const bool replace = catalog.tables.contains(catalog.tableKey(table.name));
            for (int attempt = 0; attempt < 3; ++attempt) {
                const auto result = loadTable(plan, table, i, connection, replace, cancel, progress);
                if (!result.retry || cancel.load() || attempt == 2) {
                    progress(i, result.item);
                    break;
                }
                progress(i, {State::Running, 0, 0, QStringLiteral("锁冲突，正在重试")});
                QThread::msleep(static_cast<unsigned long>(150 * (attempt + 1)));
            }
        }
    };
    std::vector<std::thread> threads;
    const int count = qMin(qBound(1, connection.workers, 16), int(jobs.size()));
    try {
        for (int i = 1; i < count; ++i) threads.emplace_back(worker);
    } catch (const std::system_error &) {
        // 系统无法再建线程时由当前线程和成功启动的线程处理剩余任务。
    }
    worker();
    for (auto &thread : threads) thread.join();
    if (cancel.load()) return QStringLiteral("导入已停止，已核验发布的项可保留并继续重试");
    if (!plan.dump.matches() || !plan.supplement.matches()) return QStringLiteral("SQL 文件发生变化，请重新分析");
    auto after = inspectDatabase(connection, cancel);
    if (!after.error.isEmpty()) return after.error;
    createObjects(plan, connection, std::move(after), previous, cancel, progress);
    return cancel.load() ? QStringLiteral("导入已停止") : QString();
}

} // namespace mysqlimport
