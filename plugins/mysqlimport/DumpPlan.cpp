// 扫描 MySQL 文本转储并划分导入任务。解析使用原始字节偏移，兼容大于 4 GiB 的文件。
#include "DumpPlan.h"

#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QStringConverter>
#include <algorithm>
#include <array>
#include <cstring>

namespace mysqlimport {
namespace {

// 限制单条语句内存，批量 INSERT 仍然允许比这个值大得多的整个文件。
constexpr qsizetype MaxStatement = 128 * 1024 * 1024;
constexpr qsizetype BatchBytes = 2 * 1024 * 1024;
constexpr qint64 TransactionBytes = 24 * 1024 * 1024;
constexpr qint64 BatchRows = 5000;

bool space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f'; }
bool wordChar(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '$' || static_cast<unsigned char>(ch) >= 128;
}

/// 语句范围包含终止符，text 本身去掉终止符，便于重组 DELIMITER 和 INSERT。
struct Statement
{
    qint64 begin = 0;
    qint64 end = 0;
    QByteArray text;
};

/// 逐行取数据，以流式词法状态处理多行字符串、版本注释和自定义终止符。
class Reader
{
public:
    Reader(QFile &file, qint64 end) : m_file(file), m_end(end) {}
    QString error;

    // 启动下一个语句。普通注释不需要进入计划，版本注释保留到语句分类。
    bool next(Statement &out, const std::atomic_bool &cancel)
    {
        if (!error.isEmpty()) return false;
        out.text.resize(0);
        bool started = false;
        char quote = '\0';
        bool block = false;
        while (!cancel.load(std::memory_order_relaxed)) {
            if (m_pos == m_line.size()) {
                m_lineStart = m_file.pos();
                if (m_lineStart >= m_end) break;
                if (!readLine()) return false;
            }
            if (!started) {
                if (m_lineStart == 0 && m_pos == 0 && m_line.startsWith("\xef\xbb\xbf")) m_pos = 3;
                while (m_pos < m_line.size() && space(m_line[m_pos])) ++m_pos;
                if (m_pos == m_line.size()) continue;
                if (lineComment(m_pos)) { m_pos = m_line.size(); continue; }
                if ((m_line[m_pos] == 'D' || m_line[m_pos] == 'd') &&
                    m_line.mid(m_pos, 10).toUpper() == "DELIMITER ") {
                    const QByteArray value = m_line.mid(m_pos + 10).trimmed();
                    if (value.isEmpty() || value.size() > 24 || value.contains(' ') ||
                        value.contains('\t') || value.contains('\\')) {
                        error = QStringLiteral("无效的 DELIMITER（字节 %1）").arg(m_lineStart + m_pos);
                        return false;
                    }
                    m_delimiter = value;
                    m_pos = m_line.size();
                    continue;
                }
                out.begin = m_lineStart + m_pos;
                started = true;
            }
            const qsizetype start = m_pos;
            const char *data = m_line.constData();
            const char *end = data + m_line.size();
            const char *cur = data + m_pos;
            const bool standard = m_delimiter == ";";
            const char first = m_delimiter.front();
            while (cur < end) {
                if (quote) {
                    const char stop[] = {quote, '\\', '\0'};
                    cur += std::strcspn(cur, stop);
                    if (cur >= end) break;
                    if (*cur == '\\' && quote != '`') {
                        cur += qMin<qsizetype>(2, end - cur);
                    } else if (*cur == quote) {
                        ++cur;
                        if (cur < end && *cur == quote) ++cur;
                        else quote = '\0';
                    } else {
                        ++cur;
                    }
                    continue;
                }
                if (block) {
                    const char *close = std::strstr(cur, "*/");
                    if (!close) { cur = end; break; }
                    cur = close + 2;
                    block = false;
                    continue;
                }
                // 常见 SQL 使用分号。C 库扫描普通片段，避免逐字节构造 Qt 字符串。
                if (standard) cur += std::strcspn(cur, "'\"`#-/;");
                if (cur >= end) break;
                if (*cur == first && end - cur >= m_delimiter.size() &&
                    std::memcmp(cur, m_delimiter.constData(), size_t(m_delimiter.size())) == 0) {
                    out.text.append(data + start, cur - data - start);
                    m_pos = cur - data + m_delimiter.size();
                    out.end = m_lineStart + m_pos;
                    if (out.text.size() > MaxStatement) {
                        error = QStringLiteral("SQL 语句超过 128 MiB（字节 %1）").arg(out.begin);
                        return false;
                    }
                    if (!out.text.trimmed().isEmpty()) return true;
                    started = false;
                    break;
                }
                if (*cur == '\'' || *cur == '"' || *cur == '`') quote = *cur;
                else if (*cur == '/' && cur + 1 < end && cur[1] == '*') { block = true; ++cur; }
                else if (lineComment(cur - data)) { cur = end; break; }
                ++cur;
            }
            if (!started) continue;
            out.text.append(data + start, cur - data - start);
            m_pos = cur - data;
            if (out.text.size() > MaxStatement) {
                error = QStringLiteral("SQL 语句超过 128 MiB（字节 %1）").arg(out.begin);
                return false;
            }
        }
        if (started && !cancel.load(std::memory_order_relaxed)) {
            const QByteArray trimmed = out.text.trimmed();
            // 普通块注释有时单独放在导出文件头部或尾部，不需要终止符。
            if (!trimmed.startsWith("/*") || trimmed.startsWith("/*!") ||
                trimmed.indexOf("*/") + 2 != trimmed.size()) {
                error = QStringLiteral("SQL 语句未结束（字节 %1）").arg(out.begin);
            }
        }
        return false;
    }

private:
    // QByteArray 版 readLine(maxSize) 会按 maxSize 分配临时空间。大部分行很短，复用小缓冲区，
    // 只对真正的长行逐段扩容，并限制总长度。
    bool readLine()
    {
        m_pos = 0;
        m_line.resize(0);
        qint64 remaining = m_end - m_lineStart;
        while (remaining > 0) {
            const qint64 capacity = qMin(remaining, qint64(m_readBuffer.size()) - 1);
            const qint64 read = m_file.readLine(m_readBuffer.data(), capacity + 1);
            if (read <= 0) {
                error = QStringLiteral("无法读取 SQL 文件的字节 %1").arg(m_lineStart);
                return false;
            }
            if (m_line.size() + read > MaxStatement || std::memchr(m_readBuffer.data(), '\0', size_t(read))) {
                error = QStringLiteral("SQL 行超过 128 MiB 或包含原始 NUL（字节 %1）").arg(m_lineStart);
                return false;
            }
            m_line.append(m_readBuffer.data(), read);
            remaining -= read;
            if (m_readBuffer[size_t(read) - 1] == '\n') break;
        }
        return true;
    }

    bool lineComment(qsizetype pos) const
    {
        return m_line[pos] == '#' || (m_line[pos] == '-' && pos + 1 < m_line.size() &&
            m_line[pos + 1] == '-' && (pos + 2 == m_line.size() || space(m_line[pos + 2])));
    }

    QFile &m_file;
    const qint64 m_end;
    QByteArray m_line;
    std::array<char, 8193> m_readBuffer;
    QByteArray m_delimiter = ";";
    qint64 m_lineStart = 0;
    qsizetype m_pos = 0;
};

/// 只取 SQL 头部的词法单元，保留位置用于替换对象名，避免改动语句体里的同名文本。
class Header
{
public:
    explicit Header(const QByteArray &sql) : m_sql(sql) {}
    qsizetype pos = 0;

    QByteArray token()
    {
        for (;;) {
            while (pos < m_sql.size() && space(m_sql[pos])) ++pos;
            if (pos == m_sql.size()) return {};
            if (m_sql[pos] == '#' || (m_sql[pos] == '-' && pos + 1 < m_sql.size() &&
                m_sql[pos + 1] == '-' && (pos + 2 == m_sql.size() || space(m_sql[pos + 2])))) {
                const qsizetype eol = m_sql.indexOf('\n', pos);
                pos = eol < 0 ? m_sql.size() : eol + 1;
            } else if (m_sql[pos] == '/' && pos + 1 < m_sql.size() && m_sql[pos + 1] == '*' &&
                       (pos + 2 == m_sql.size() || m_sql[pos + 2] != '!')) {
                const qsizetype end = m_sql.indexOf("*/", pos + 2);
                pos = end < 0 ? m_sql.size() : end + 2;
            } else {
                break;
            }
        }
        const qsizetype start = pos;
        if (pos == m_sql.size()) return {};
        const char ch = m_sql[pos++];
        if (ch == '`' || ch == '\'' || ch == '"') {
            while (pos < m_sql.size()) {
                if (m_sql[pos++] == ch) {
                    if (pos == m_sql.size() || m_sql[pos] != ch) break;
                    ++pos;
                } else if (m_sql[pos - 1] == '\\' && ch != '`' && pos < m_sql.size()) {
                    ++pos;
                }
            }
        } else if (wordChar(ch)) {
            while (pos < m_sql.size() && wordChar(m_sql[pos])) ++pos;
        }
        return m_sql.mid(start, pos - start);
    }

    bool take(const QByteArray &expected)
    {
        const qsizetype previous = pos;
        if (token().toUpper() == expected) return true;
        pos = previous;
        return false;
    }

    // 允许文件里的限定名，执行时只会将末尾名称引用到用户选定的目标库。
    QString name()
    {
        QByteArray part = token();
        if (take(".")) part = token();
        if (part.isEmpty()) return {};
        if (part.front() == '`' || part.front() == '"') {
            if (part.size() < 3 || part.front() != part.back()) return {};
            const char quote = part.front();
            part = part.mid(1, part.size() - 2);
            part.replace(QByteArray(2, quote), QByteArray(1, quote));
        } else if (!std::all_of(part.cbegin(), part.cend(), wordChar)) {
            return {};
        }
        QStringDecoder decoder(QStringDecoder::Utf8);
        const QString decoded = decoder.decode(part);
        if (decoder.hasError() || decoded.contains(QLatin1Char('\n')) || decoded.contains(QLatin1Char('\r')) ||
            decoded.contains(QLatin1Char('\t')) || decoded.size() > 64) return {};
        return decoded;
    }

private:
    const QByteArray &m_sql;
};

// 只有存储程序体内允许多个分号。检查自定义 DELIMITER 内有没有拼接另一条顶层语句。
bool singleDefinition(const QByteArray &sql, bool compound)
{
    Header h(sql);
    QVector<QByteArray> blocks;
    for (QByteArray t = h.token(); !t.isEmpty(); t = h.token()) {
        t = t.toUpper();
        if (t == "/" && h.take("*") && h.take("!")) {
            // mysqldump 会用版本注释包围分区 DDL，注释内不应另含语句终止符。
            const qsizetype end = sql.indexOf("*/", h.pos);
            if (end < 0 || sql.mid(h.pos, end - h.pos).contains(';')) return false;
            h.pos = end + 2;
        } else if (t == ";" && blocks.isEmpty()) {
            return h.token().isEmpty();
        } else if (compound && (t == "BEGIN" || (t == "CASE" && !blocks.isEmpty()))) {
            blocks.append(t);
        } else if (compound && t == "END" && !blocks.isEmpty()) {
            if (h.take("IF") || h.take("WHILE") || h.take("REPEAT") || h.take("LOOP")) continue;
            h.take("CASE");
            blocks.removeLast();
        }
    }
    return blocks.isEmpty();
}

// mysqldump 会用连续的 /*!版本号 ... */ 包住 SET、视图和例程头部。
QByteArray unwrap(const QByteArray &raw)
{
    QByteArray sql = raw.trimmed();
    while (sql.startsWith("/*") && !sql.startsWith("/*!")) {
        const qsizetype end = sql.indexOf("*/");
        if (end < 0) return {};
        sql = sql.mid(end + 2).trimmed();
    }
    if (!sql.startsWith("/*!")) return sql;
    QByteArray result;
    while (sql.startsWith("/*!")) {
        const qsizetype end = sql.indexOf("*/");
        if (end < 0) return {};
        qsizetype start = 3;
        while (start < end && sql[start] >= '0' && sql[start] <= '9') ++start;
        result += sql.mid(start, end - start).trimmed() + ' ';
        sql = sql.mid(end + 2).trimmed();
    }
    return (result + sql).trimmed();
}

/// INSERT 的头部在同一表内通常完全相同，缓存它避免逐行解码表名与列名。
struct InsertHead
{
    QString table;
    QByteArray prefix;
    QByteArray columns;
};

bool insertHead(const QByteArray &sql, InsertHead &head)
{
    if (!head.prefix.isEmpty() && sql.startsWith(head.prefix)) return true;
    Header h(sql);
    if (!h.take("INSERT") || !h.take("INTO")) return false;
    const QString name = h.name();
    if (name.isEmpty()) return false;
    const qsizetype columnStart = h.pos;
    if (h.take("(")) {
        do {
            if (h.name().isEmpty()) return false;
        } while (h.take(","));
        if (!h.take(")")) return false;
    }
    const qsizetype columnEnd = h.pos;
    if (!h.take("VALUES") && !h.take("VALUE")) return false;
    while (h.pos < sql.size() && space(sql[h.pos])) ++h.pos;
    if (h.pos == sql.size() || sql[h.pos] != '(') return false;
    head = {name, sql.left(h.pos), sql.mid(columnStart, columnEnd - columnStart)};
    return true;
}

// 值区只接受转储字面量元组，避免函数、子查询或追加 UPDATE 破坏表之间的独立性。
qint64 countTuples(const QByteArray &sql, qsizetype start)
{
    const char *p = sql.constData() + start;
    const char *end = sql.constData() + sql.size();
    qint64 rows = 0;
    while (p < end) {
        if (*p++ != '(') return -1;
        while (p < end && *p != ')') {
            if (*p == '\'' || *p == '"') {
                const char quote = *p++;
                const char stop[] = {quote, '\\', '\0'};
                for (;;) {
                    p += std::strcspn(p, stop);
                    if (p == end) return -1;
                    if (*p == '\\') {
                        if (end - p < 2) return -1;
                        p += 2;
                    } else {
                        ++p;
                        if (p == end || *p != quote) break;
                        ++p;
                    }
                }
            } else {
                if (*p == '(' || *p == ';' || *p == '`' || *p == '@' || *p == '#' ||
                    (*p == '/' && p + 1 < end && p[1] == '*') ||
                    (*p == '-' && end - p > 2 && p[1] == '-' && space(p[2]))) return -1;
                ++p;
            }
        }
        if (p == end) return -1;
        ++p;
        ++rows;
        while (p < end && space(*p)) ++p;
        if (p == end) return rows;
        if (*p++ != ',') return -1;
        while (p < end && space(*p)) ++p;
    }
    return -1;
}

const QRegularExpression Engine(QStringLiteral(R"(\bENGINE\s*=\s*([A-Za-z0-9_]+))"),
                                QRegularExpression::CaseInsensitiveOption);
const QRegularExpression UnsupportedTable(QStringLiteral(
    R"(\bFOREIGN\s+KEY\b|\b(?:DATA\s+DIRECTORY|INDEX\s+DIRECTORY|TABLESPACE|CONNECTION)\s*(?:=|['`]))"),
    QRegularExpression::CaseInsensitiveOption);
const QRegularExpression RangePartition(QStringLiteral(R"(\bPARTITION\s+BY\s+RANGE\b)"),
                                       QRegularExpression::CaseInsensitiveOption);
const QRegularExpression PartitionPart(QStringLiteral(
    R"(\bPARTITION\s+(`[^`]+`|[\w$]+)\s+(VALUES\s+LESS\s+THAN)?)"),
    QRegularExpression::CaseInsensitiveOption);

/// RANGE 分区用于验证补充 DDL 的表名、分区表达式和分区集合。
struct Partitions
{
    qsizetype offset = -1;
    QString expression;
    QSet<QString> names;
    bool missing = false;
};

Partitions partitions(const QByteArray &ddl)
{
    const QString text = QString::fromUtf8(ddl);
    const auto start = RangePartition.match(text);
    if (!start.hasMatch()) return {};
    auto entries = PartitionPart.globalMatch(text, start.capturedEnd());
    Partitions result;
    result.offset = text.left(start.capturedStart()).toUtf8().size();
    while (entries.hasNext()) {
        const auto entry = entries.next();
        if (result.names.isEmpty()) {
            result.expression = text.mid(start.capturedEnd(), entry.capturedStart() - start.capturedEnd()).toCaseFolded();
            result.expression.remove(QRegularExpression(QStringLiteral(R"(\bpartitions\s+\d+|[\s`"]+)")));
        }
        QString key = entry.captured(1).toCaseFolded();
        key.remove(QLatin1Char('`'));
        result.names.insert(key);
        result.missing = result.missing || entry.captured(2).isEmpty();
    }
    return result;
}

bool safeTable(const QByteArray &suffix)
{
    const QString text = QString::fromUtf8(suffix);
    const auto engine = Engine.match(text);
    static const QRegularExpression select(QStringLiteral(R"(\bAS\s+(?:SELECT|WITH)\b|\bREFERENCES\s+`?[\w$]+)"),
                                           QRegularExpression::CaseInsensitiveOption);
    return !UnsupportedTable.match(text).hasMatch() && !select.match(text).hasMatch() && singleDefinition(suffix, false) &&
           (!engine.hasMatch() || engine.captured(1).compare(QStringLiteral("InnoDB"), Qt::CaseInsensitive) == 0);
}

// 识别 CREATE 头部；把 DEFINER 归到连接账号，并去掉目标对象名上的库限定。
bool objectFrom(const QByteArray &sql, Object &out)
{
    Header h(sql);
    if (!h.take("CREATE")) return false;
    if (h.take("OR") && !h.take("REPLACE")) return false;
    QByteArray options;
    for (;;) {
        if (h.take("ALGORITHM")) {
            if (!h.take("=")) return false;
            const QByteArray algorithm = h.token().toUpper();
            if (algorithm != "UNDEFINED" && algorithm != "MERGE" && algorithm != "TEMPTABLE") return false;
            options += " ALGORITHM=" + algorithm;
        } else if (h.take("DEFINER")) {
            if (!h.take("=") || h.token().isEmpty()) return false;
            if (h.take("@") && h.token().isEmpty()) return false;
        } else if (h.take("SQL")) {
            if (!h.take("SECURITY")) return false;
            const QByteArray security = h.token().toUpper();
            if (security != "DEFINER" && security != "INVOKER") return false;
            options += " SQL SECURITY " + security;
        } else {
            break;
        }
    }
    const QByteArray kind = h.token().toUpper();
    if (kind == "VIEW") out.type = ObjectType::View;
    else if (kind == "FUNCTION") out.type = ObjectType::Function;
    else if (kind == "PROCEDURE") out.type = ObjectType::Procedure;
    else if (kind == "TRIGGER") out.type = ObjectType::Trigger;
    else if (kind == "EVENT") out.type = ObjectType::Event;
    else return false;
    if (h.take("IF") && (!h.take("NOT") || !h.take("EXISTS"))) return false;
    out.name = h.name();
    if (out.name.isEmpty()) return false;
    QByteArray suffix = sql.mid(h.pos);
    if (out.type == ObjectType::Function || out.type == ObjectType::Procedure) {
        if (suffix.simplified() == "()" || suffix.simplified() == "( )")
            out.problem = QStringLiteral("导出缺少例程定义，可提供补充 SQL");
    }
    if (out.type == ObjectType::Event) {
        // 事件恢复成禁用状态，避免还原时执行定时业务写入。只改 DO 之前的事件属性。
        Header schedule(suffix);
        qsizetype insertion = -1;
        qsizetype oldStart = -1;
        qsizetype oldEnd = -1;
        while (true) {
            const qsizetype before = schedule.pos;
            const QByteArray token = schedule.token().toUpper();
            if (token.isEmpty()) return false;
            if (token == "ENABLE" || token == "DISABLE") {
                oldStart = before;
                if (schedule.take("ON")) {
                    if (!schedule.take("SLAVE") && !schedule.take("REPLICA")) return false;
                }
                oldEnd = schedule.pos;
            }
            if (token == "COMMENT" && insertion < 0) insertion = before;
            if (token == "DO") {
                if (insertion < 0) insertion = before;
                break;
            }
        }
        if (oldStart >= 0) suffix.replace(oldStart, oldEnd - oldStart, " DISABLE");
        else suffix.insert(insertion, " DISABLE");
    }
    out.ddl = "CREATE" + options + ' ' + kind + ' ' + quoteIdentifier(out.name) + suffix;
    return singleDefinition(out.ddl, out.type != ObjectType::View);
}

// 导出器的状态保存、锁表、禁用索引由导入器自己的会话与事务管理，源库选择也不执行。
bool skipDumpCommand(const QByteArray &sql, QByteArray &timeZone)
{
    Header h(sql);
    if (h.take("SET")) {
        h.take("SESSION"); // SET x 与 SET SESSION x 都出现在转储中。
        const QByteArray key = h.token().toUpper();
        if (key == "NAMES") {
            const QByteArray charset = h.token().trimmed().toLower();
            return charset == "utf8" || charset == "utf8mb4" || charset == "utf8mb3" ||
                   charset == "'utf8'" || charset == "'utf8mb4'";
        }
        if (key == "TIME_ZONE" && h.take("=")) {
            const QByteArray value = h.token();
            static const QRegularExpression zone(QStringLiteral(R"(^'(?:[+-]\d{2}:\d{2}|SYSTEM)'$)"),
                                                 QRegularExpression::CaseInsensitiveOption);
            if (zone.match(QString::fromLatin1(value)).hasMatch()) { timeZone = value; return true; }
            return value == "@"; // mysqldump 在文件尾恢复旧的会话时区。
        }
        static const QSet<QByteArray> attributes = {"@", "SQL_MODE", "FOREIGN_KEY_CHECKS", "UNIQUE_CHECKS",
            "SQL_NOTES", "AUTOCOMMIT", "CHARACTER_SET_CLIENT", "CHARACTER_SET_RESULTS", "COLLATION_CONNECTION"};
        return attributes.contains(key);
    }
    if (h.take("USE")) return !h.name().isEmpty();
    if (h.take("CREATE") && h.take("DATABASE")) return true;
    h.pos = 0;
    if (h.take("DROP")) {
        const QByteArray type = h.token().toUpper();
        return type == "TABLE" || type == "VIEW" || type == "TRIGGER" || type == "EVENT" ||
               type == "PROCEDURE" || type == "FUNCTION";
    }
    if (h.take("LOCK")) return h.take("TABLES");
    if (h.take("UNLOCK")) return h.take("TABLES");
    if (h.take("COMMIT") || (h.take("START") && h.take("TRANSACTION"))) return true;
    if (h.take("ALTER") && h.take("TABLE") && !h.name().isEmpty())
        return (h.take("ENABLE") || h.take("DISABLE")) && h.take("KEYS");
    return false;
}

// 扫描 INSERT 时只在表切换或语句间隔时追加范围，数千万行不会生成数千万条计划。
void parseFile(Plan &plan, const FileStamp &stamp, const std::atomic_bool &cancel,
               const std::function<void(qint64,qint64)> &progress)
{
    QFile file(stamp.path);
    if (!file.open(QIODevice::ReadOnly)) { plan.error = file.errorString(); return; }
    Reader reader(file, stamp.size);
    Statement stmt;
    QHash<QString, int> tables;
    QHash<QString, int> objects;
    InsertHead head;
    int lastTable = -1;
    int headTable = -1;
    qint64 nextReport = 0;
    QString sourceSchema;
    while (reader.next(stmt, cancel)) {
        if (progress && stmt.end >= nextReport) {
            progress(stmt.end, stamp.size);
            nextReport = stmt.end + 8 * 1024 * 1024;
        }
        const bool cached = !head.prefix.isEmpty() && stmt.text.startsWith(head.prefix);
        if (cached || stmt.text.startsWith("INSERT ") || stmt.text.left(7).toUpper() == "INSERT ") {
            if ((!cached && !insertHead(stmt.text, head)) ||
                (!cached && (headTable = tables.value(head.table, -1)) < 0)) {
                plan.error = QStringLiteral("INSERT 缺少同名表结构或不是 VALUES 转储（字节 %1）").arg(stmt.begin);
                return;
            }
            const qint64 rows = countTuples(stmt.text, head.prefix.size());
            if (rows < 1) {
                plan.error = QStringLiteral("不支持的 INSERT 值区（表 %1，字节 %2）").arg(head.table).arg(stmt.begin);
                return;
            }
            auto &table = plan.tables[headTable];
            if (lastTable == headTable) {
                table.bytes += stmt.end - table.ranges.last().end;
                table.ranges.last().end = stmt.end;
            } else {
                table.ranges.append({stmt.begin, stmt.end});
                table.bytes += stmt.end - stmt.begin;
            }
            table.rows += rows;
            plan.rows += rows;
            lastTable = headTable;
            continue;
        }
        lastTable = -1;
        const QByteArray sql = unwrap(stmt.text);
        if (sql.isEmpty()) continue;
        Header h(sql);
        if (h.take("USE")) {
            const QString schema = h.name();
            if (schema.isEmpty() || (!sourceSchema.isEmpty() && schema != sourceSchema)) {
                plan.error = QStringLiteral("每个任务只接受一个源库的转储（字节 %1）").arg(stmt.begin);
                return;
            }
            sourceSchema = schema;
            continue;
        }
        if (h.take("CREATE") && h.take("TABLE")) {
            if (h.take("IF") && (!h.take("NOT") || !h.take("EXISTS"))) {
                plan.error = QStringLiteral("无法识别的 CREATE TABLE（字节 %1）").arg(stmt.begin); return;
            }
            const QString name = h.name();
            const QByteArray suffix = sql.mid(h.pos);
            if (name.isEmpty() || !suffix.trimmed().startsWith('(') || tables.contains(name)) {
                plan.error = QStringLiteral("重复或无法识别的表结构（字节 %1）").arg(stmt.begin); return;
            }
            Table table{name, suffix, {}, 0, 0, {}};
            if (!safeTable(suffix)) table.problem = QStringLiteral("暂存发布仅支持无物理外键的 InnoDB 表");
            else if (partitions(suffix).missing) table.problem = QStringLiteral("RANGE 分区缺少边界，可提供补充 SQL");
            tables.insert(name, int(plan.tables.size()));
            plan.tables.append(std::move(table));
            continue;
        }
        Object object;
        if (objectFrom(sql, object)) {
            const QString key = objectTypeName(object.type) + QLatin1Char(':') + object.name.toCaseFolded();
            if (objects.contains(key)) plan.objects[objects.value(key)] = std::move(object);
            else {
                objects.insert(key, int(plan.objects.size()));
                plan.objects.append(std::move(object));
            }
        } else if (!skipDumpCommand(sql, plan.timeZone)) {
            plan.error = QStringLiteral("不支持的顶层 SQL 语句（字节 %1）").arg(stmt.begin);
            return;
        }
    }
    if (cancel.load(std::memory_order_relaxed)) plan.error = QStringLiteral("分析已停止");
    else if (!reader.error.isEmpty()) plan.error = reader.error;
    if (progress) progress(stamp.size, stamp.size);
}

FileStamp stampFile(const QString &path)
{
    const QFileInfo info(path);
    return {info.absoluteFilePath(), info.size(), info.lastModified()};
}

} // namespace

bool FileStamp::matches() const
{
    if (path.isEmpty()) return true;
    const QFileInfo info(path);
    return info.isFile() && info.size() == size && info.lastModified() == modified;
}

QByteArray quoteIdentifier(const QString &name)
{
    QByteArray utf8 = name.toUtf8();
    return '`' + utf8.replace("`", "``") + '`';
}

QString objectTypeName(ObjectType type)
{
    switch (type) {
    case ObjectType::Function: return QStringLiteral("FUNCTION");
    case ObjectType::Procedure: return QStringLiteral("PROCEDURE");
    case ObjectType::View: return QStringLiteral("VIEW");
    case ObjectType::Trigger: return QStringLiteral("TRIGGER");
    case ObjectType::Event: return QStringLiteral("EVENT");
    }
    return {};
}

Plan analyzeDump(const QString &path, const QString &supplement, const std::atomic_bool &cancel,
                 const std::function<void(qint64,qint64)> &progress)
{
    Plan plan;
    plan.dump = stampFile(path);
    parseFile(plan, plan.dump, cancel, progress);
    if (!plan.error.isEmpty()) return plan;
    if (!supplement.isEmpty()) {
        plan.supplement = stampFile(supplement);
        Plan extra;
        parseFile(extra, plan.supplement, cancel, {});
        if (!extra.error.isEmpty() || extra.rows != 0) {
            plan.error = QStringLiteral("补充 SQL 应只包含结构定义。%1").arg(extra.error);
            return plan;
        }
        QHash<QString, const Table *> tables;
        for (const auto &table : extra.tables) tables.insert(table.name, &table);
        for (auto &table : plan.tables) {
            const auto *other = tables.value(table.name, nullptr);
            if (!other || !other->problem.isEmpty() || table.problem.isEmpty()) continue;
            const auto original = partitions(table.ddlSuffix);
            const auto replacement = partitions(other->ddlSuffix);
            if (original.missing && replacement.offset >= 0 && !replacement.missing &&
                original.expression == replacement.expression && original.names == replacement.names) {
                table.ddlSuffix = table.ddlSuffix.left(original.offset) + other->ddlSuffix.mid(replacement.offset);
                if (safeTable(table.ddlSuffix)) {
                    table.problem.clear();
                    plan.notes.append(QStringLiteral("已补齐分区边界  %1").arg(table.name));
                }
            }
        }
        for (auto &object : plan.objects) {
            if (object.problem.isEmpty()) continue;
            const auto it = std::find_if(extra.objects.cbegin(), extra.objects.cend(), [&](const Object &x) {
                return x.type == object.type && x.name.compare(object.name, Qt::CaseInsensitive) == 0 && x.problem.isEmpty();
            });
            if (it != extra.objects.cend()) {
                object = *it;
                plan.notes.append(QStringLiteral("已补齐例程定义  %1").arg(object.name));
            }
        }
    }
    for (const auto &table : plan.tables) plan.dataBytes += table.bytes;
    if (plan.tables.isEmpty() && plan.objects.isEmpty()) plan.error = QStringLiteral("文件中没有可识别的表或数据库对象");
    if (!plan.dump.matches() || !plan.supplement.matches()) plan.error = QStringLiteral("分析期间 SQL 文件发生变化");
    return plan;
}

QString streamInserts(const FileStamp &dump, const Table &table, const QString &stage,
                      const std::atomic_bool &cancel, const std::function<bool(const QByteArray &)> &emitSql,
                      const std::function<void(qint64,qint64)> &progress)
{
    QFile file(dump.path);
    if (!dump.matches() || !file.open(QIODevice::ReadOnly)) return QStringLiteral("源 SQL 已变化或无法读取");
    const QByteArray target = "INSERT INTO " + quoteIdentifier(stage);
    QByteArray batch;
    InsertHead head;
    qint64 rows = 0, batchRows = 0, txBytes = 0, finished = 0, nextReport = 0;
    const auto flush = [&]() {
        if (batch.isEmpty()) return true;
        batch += ";\n";
        if (!emitSql(batch)) return false;
        txBytes += batch.size();
        batch.clear();
        batchRows = 0;
        if (txBytes < TransactionBytes) return true;
        txBytes = 0;
        return emitSql("COMMIT;\n");
    };
    for (const auto &range : table.ranges) {
        if (!file.seek(range.begin)) return file.errorString();
        Reader reader(file, range.end);
        Statement stmt;
        while (reader.next(stmt, cancel)) {
            const QByteArray previous = head.prefix;
            if (!insertHead(stmt.text, head) || head.table != table.name)
                return QStringLiteral("数据范围内的 INSERT 已变化（字节 %1）").arg(stmt.begin);
            const qint64 count = countTuples(stmt.text, head.prefix.size());
            if (count < 1) return QStringLiteral("无法读取 INSERT（字节 %1）").arg(stmt.begin);
            const qsizetype valueBytes = stmt.text.size() - head.prefix.size();
            if (!batch.isEmpty() && (previous != head.prefix || batch.size() + valueBytes > BatchBytes ||
                                      batchRows + count > BatchRows) && !flush()) return QStringLiteral("MySQL 客户端中断");
            if (batch.isEmpty()) batch = target + head.columns + " VALUES ";
            else batch += ',';
            batch.append(stmt.text.constData() + head.prefix.size(), valueBytes);
            rows += count;
            batchRows += count;
            const qint64 scanned = finished + stmt.end - range.begin;
            if (scanned >= nextReport) {
                progress(scanned, rows);
                nextReport = scanned + 4 * 1024 * 1024;
            }
        }
        if (cancel.load(std::memory_order_relaxed)) return QStringLiteral("导入已停止");
        if (!reader.error.isEmpty()) return reader.error;
        finished += range.end - range.begin;
    }
    if (rows != table.rows) return QStringLiteral("重新读取的行数与分析不一致，可能是文件变化或连接中断");
    if (!flush() || !emitSql("COMMIT;\n")) return QStringLiteral("MySQL 客户端中断");
    progress(table.bytes, rows);
    return {};
}

} // namespace mysqlimport
