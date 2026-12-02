// 组装 MySQL 并发导入面板与后台任务。控件状态属于面板，活动任务可被不同面板查看。
#include "MySqlImportTool.h"

#include "ClientLocator.h"
#include "ImportRunner.h"
#include "LayoutMetrics.h"
#include "ThemePalette.h"

#include <QCheckBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMessageBox>
#include <QMutex>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSpinBox>
#include <QTableWidget>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>

namespace mysqlimport {

/// 状态快照供界面取用，文件位置和连接目标可展示，密码不会出现在快照中。
struct Snapshot
{
    enum Phase { Idle, Analyzing, Ready, Importing, Finished, Failed } phase = Idle;
    int generation = 0;
    QString path, supplement, message;
    Connection destination;
    std::shared_ptr<const Plan> plan;
    Catalog catalog;
    QVector<Item> items;
    qint64 scanned = 0;
    qint64 scanSize = 0;
    bool stopping = false;
};

/// 一个插件只执行一个写入任务。退出宿主时取消并等待工作线程收尾，避免 DLL 卸载后仍执行代码。
class Session : public QObject
{
public:
    ~Session() override
    {
        m_cancel.store(true);
        if (m_thread) {
            m_thread->wait();
            delete m_thread;
        }
    }

    Snapshot snapshot() const
    {
        QMutexLocker lock(&m_mutex);
        return m_snapshot;
    }

    // 分析和 MySQL 目录读取都在后台做。分析出错时保持完整诊断，界面可重新提交。
    int analyze(QString path, QString extra, Connection options)
    {
        if (m_thread) return -1;
        m_cancel.store(false);
        int generation;
        {
            QMutexLocker lock(&m_mutex);
            generation = m_snapshot.generation + 1;
            m_snapshot = {};
            m_snapshot.generation = generation;
            m_snapshot.phase = Snapshot::Analyzing;
            m_snapshot.path = path;
            m_snapshot.supplement = extra;
            m_snapshot.destination = options;
            m_snapshot.destination.password.clear();
            m_options = options;
        }
        launch([this, path = std::move(path), extra = std::move(extra), options = std::move(options)] {
            const auto catalog = inspectDatabase(options, m_cancel);
            if (!catalog.error.isEmpty()) {
                QMutexLocker lock(&m_mutex);
                m_snapshot.message = catalog.error;
                m_snapshot.phase = Snapshot::Failed;
                return;
            }
            auto plan = std::make_shared<Plan>(analyzeDump(path, extra, m_cancel, [this](qint64 done, qint64 total) {
                QMutexLocker lock(&m_mutex);
                m_snapshot.scanned = done;
                m_snapshot.scanSize = total;
            }));
            QMutexLocker lock(&m_mutex);
            if (!plan->error.isEmpty()) {
                m_snapshot.phase = Snapshot::Failed;
                m_snapshot.message = plan->error;
                return;
            }
            m_snapshot.catalog = catalog;
            m_snapshot.items.resize(plan->tables.size() + plan->objects.size());
            for (qsizetype i = 0; i < plan->tables.size(); ++i) {
                const auto &table = plan->tables[i];
                const QString key = catalog.tableKey(table.name);
                if (!table.problem.isEmpty()) m_snapshot.items[i].detail = table.problem;
                else if (catalog.tables.contains(key)) m_snapshot.items[i].detail = QStringLiteral("目标已有同名对象");
            }
            for (qsizetype i = 0; i < plan->objects.size(); ++i) {
                const auto &object = plan->objects[i];
                auto &item = m_snapshot.items[plan->tables.size() + i];
                if (!object.problem.isEmpty()) item.detail = object.problem;
                else if (catalog.objects.contains(catalog.objectKey(object.type, object.name)))
                    item.detail = QStringLiteral("目标已有同名对象");
            }
            m_snapshot.plan = std::move(plan);
            m_snapshot.phase = Snapshot::Ready;
        });
        return generation;
    }

    // 传入的是分析过的快照。重试沿用首次的替换选项，仅重新运行未发布的项。
    void start(QSet<QString> approvedReplacements, bool retry)
    {
        if (m_thread) return;
        Snapshot current;
        {
            QMutexLocker lock(&m_mutex);
            if ((!retry && m_snapshot.phase != Snapshot::Ready) ||
                (retry && m_snapshot.phase != Snapshot::Finished)) return;
            if (!retry) m_replace = std::move(approvedReplacements);
            m_snapshot.phase = Snapshot::Importing;
            m_snapshot.message.clear();
            m_snapshot.stopping = false;
            m_cancel.store(false);
            current = m_snapshot;
            for (auto &item : m_snapshot.items) {
                if (item.state != State::Done && item.state != State::Kept) item = {};
            }
        }
        launch([this, plan = std::move(current.plan), previous = std::move(current.items)] {
            const QString error = importDump(*plan, m_options, m_replace, previous, m_cancel,
                [this](int index, const Item &item) {
                    QMutexLocker lock(&m_mutex);
                    m_snapshot.items[index] = item;
                });
            QMutexLocker lock(&m_mutex);
            m_snapshot.phase = Snapshot::Finished;
            m_snapshot.message = error;
            const bool retriable = std::any_of(m_snapshot.items.cbegin(), m_snapshot.items.cend(), [](const Item &item) {
                return item.state != State::Done && item.state != State::Kept;
            });
            if (!retriable) m_options.password.clear();
        });
    }

    void stop()
    {
        QMutexLocker lock(&m_mutex);
        m_snapshot.stopping = true;
        m_cancel.store(true);
    }

private:
    // 只有 GUI 线程管理 QThread 指针。工作线程通过锁提交状态，不持有面板指针。
    void launch(std::function<void()> function)
    {
        m_thread = QThread::create(std::move(function));
        connect(m_thread, &QThread::finished, this, [this] {
            auto *finished = m_thread;
            m_thread = nullptr;
            delete finished;
        });
        m_thread->start();
    }

    mutable QMutex m_mutex;
    Snapshot m_snapshot;
    QThread *m_thread = nullptr;
    Connection m_options;
    std::atomic_bool m_cancel{false};
    QSet<QString> m_replace;
};

namespace {

// 使用系统区域设置展示字节和条数，JSON 结果仍使用整数。
QString bytesText(qint64 bytes) { return QLocale().formattedDataSize(bytes, 1); }
QString numberText(qint64 rows) { return QLocale().toString(rows); }

QString stateText(State state)
{
    switch (state) {
    case State::Pending: return QStringLiteral("待导入");
    case State::Running: return QStringLiteral("导入中");
    case State::Done: return QStringLiteral("完成");
    case State::Kept: return QStringLiteral("保留已有");
    case State::Failed: return QStringLiteral("失败");
    case State::Stopped: return QStringLiteral("已停止");
    }
    return {};
}

// 供表格和结构化报告共用编号映射，两个地方都不会依赖 QWidget 索引去找真实目标名。
QPair<QString, QString> itemName(const Plan &plan, qsizetype index)
{
    if (index < plan.tables.size()) return {plan.tables[index].name, QStringLiteral("TABLE")};
    const auto &object = plan.objects[index - plan.tables.size()];
    return {object.name, objectTypeName(object.type)};
}

/// 导入面板只存输入框和呈现状态，离开页面时后台任务仍由 Session 持有。
class Panel : public QWidget
{
public:
    explicit Panel(Session &session) : m_session(session)
    {
        const int margin = xtools::layout::kPageMargin;
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(margin, 0, margin, 16);
        layout->setSpacing(9);
        auto *form = new QGridLayout;
        form->setHorizontalSpacing(8);
        form->setVerticalSpacing(5);
        m_path = fileRow(form, 0, QStringLiteral("SQL 文件"), QStringLiteral("选择 MySQL 文本转储"), true);
        m_extra = fileRow(form, 1, QStringLiteral("补充 DDL"), QStringLiteral("可选，用于补齐分区边界或例程"), true);
        m_client = fileRow(form, 2, QStringLiteral("MySQL 客户端"), QStringLiteral("留空自动查找，也可手动选择程序"), false);
        m_client->setText(resolveClient());
        form->setColumnStretch(1, 1);
        layout->addLayout(form);

        auto *connection = new QGridLayout;
        connection->setHorizontalSpacing(8);
        connection->setVerticalSpacing(5);
        m_host = new QLineEdit(QStringLiteral("localhost"), this);
        m_port = new QSpinBox(this);
        m_port->setRange(1, 65535);
        m_port->setValue(3306);
        m_port->setMaximumWidth(112);
        m_database = new QLineEdit(this);
        m_database->setPlaceholderText(QStringLiteral("已存在的目标库"));
        m_user = new QLineEdit(QStringLiteral("root"), this);
        m_password = new QLineEdit(this);
        m_password->setEchoMode(QLineEdit::Password);
        m_password->setPlaceholderText(QStringLiteral("按目标库账号填写"));
        m_workers = new QSpinBox(this);
        m_workers->setRange(1, 16);
        m_workers->setValue(8);
        m_workers->setMaximumWidth(112);
        addField(connection, 0, 0, QStringLiteral("主机"), m_host);
        addField(connection, 0, 2, QStringLiteral("端口"), m_port);
        addField(connection, 0, 4, QStringLiteral("数据库"), m_database);
        addField(connection, 1, 0, QStringLiteral("用户"), m_user);
        addField(connection, 1, 2, QStringLiteral("密码"), m_password);
        addField(connection, 1, 4, QStringLiteral("并发数"), m_workers);
        connection->setColumnStretch(1, 2);
        connection->setColumnStretch(3, 2);
        connection->setColumnStretch(5, 3);
        layout->addLayout(connection);

        m_replace = new QCheckBox(QStringLiteral("替换同名表"), this);
        m_replace->setToolTip(QStringLiteral("只替换没有物理外键和触发器的 InnoDB 表。已有同名视图、例程和事件保留。"));
        m_analyze = new QPushButton(QStringLiteral("分析文件"), this);
        m_start = new QPushButton(QStringLiteral("开始导入"), this);
        m_start->setProperty("accent", true);
        xtools::theme::applyStyle(m_start, QStringLiteral(
            "QPushButton:disabled { background: @bg; color: @text-faint; border-color: @border; }"));
        m_retry = new QPushButton(QStringLiteral("重试未完成"), this);
        m_stop = new QPushButton(QStringLiteral("停止"), this);
        m_export = new QPushButton(QStringLiteral("导出结果"), this);
        auto *actions = new QHBoxLayout;
        actions->addWidget(m_replace);
        actions->addStretch();
        for (auto *button : {m_analyze, m_start, m_retry, m_stop, m_export}) actions->addWidget(button);
        layout->addLayout(actions);

        m_progress = new QProgressBar(this);
        m_progress->setRange(0, 1000);
        m_progress->setTextVisible(false);
        m_progress->setFixedHeight(7);
        xtools::theme::applyStyle(m_progress, QStringLiteral(
            "QProgressBar { border: 0; border-radius: 3px; background: @border; } "
            "QProgressBar::chunk { border-radius: 3px; background: @accent; }"));
        layout->addWidget(m_progress);
        m_summary = new QLabel(this);
        m_summary->setWordWrap(true);
        m_summary->setTextFormat(Qt::PlainText);
        layout->addWidget(m_summary);

        m_table = new QTableWidget(0, 4, this);
        m_table->setHorizontalHeaderLabels({QStringLiteral("表 / 对象"), QStringLiteral("数据行数"),
                                            QStringLiteral("进度"), QStringLiteral("状态")});
        m_table->verticalHeader()->hide();
        m_table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
        m_table->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
        m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
        m_table->setAlternatingRowColors(true);
        m_table->setMinimumHeight(72);
        xtools::theme::applyStyle(m_table, QStringLiteral(
            "QTableWidget { border: 1px solid @border; border-radius: 8px; gridline-color: @border-subtle; }"
            "QHeaderView::section { background: @card; color: @text; padding: 6px 8px; border: 0; "
            "border-bottom: 1px solid @border; }"));
        layout->addWidget(m_table, 1);

        m_controls += {m_path, m_extra, m_client, m_host, m_port, m_database, m_user, m_password, m_workers};
        for (auto *field : {m_path, m_extra, m_client, m_host, m_database, m_user, m_password}) {
            connect(field, &QLineEdit::textChanged, this, [this] { if (!m_sync) m_edited = true; });
        }
        for (auto *field : {m_port, m_workers}) {
            connect(field, &QSpinBox::valueChanged, this, [this] { if (!m_sync) m_edited = true; });
        }
        connect(m_analyze, &QPushButton::clicked, this, [this] { analyze(); });
        connect(m_start, &QPushButton::clicked, this, [this] { start(); });
        connect(m_retry, &QPushButton::clicked, this, [this] { if (!m_edited) m_session.start({}, true); });
        connect(m_stop, &QPushButton::clicked, this, [this] { m_session.stop(); });
        connect(m_export, &QPushButton::clicked, this, [this] { saveReport(); });
        auto *timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { render(); });
        timer->start(250);
        render();
    }

private:
    QLineEdit *fileRow(QGridLayout *layout, int row, const QString &label, const QString &hint, bool sql)
    {
        auto *name = new QLabel(label, this);
        auto *field = new QLineEdit(this);
        auto *choose = new QPushButton(QStringLiteral("选择…"), this);
        name->setBuddy(field);
        field->setPlaceholderText(hint);
        layout->addWidget(name, row, 0);
        layout->addWidget(field, row, 1);
        layout->addWidget(choose, row, 2);
        m_controls.append(choose);
        connect(choose, &QPushButton::clicked, this, [this, field, label, sql] {
            const QString path = QFileDialog::getOpenFileName(this, label, field->text(),
                sql ? QStringLiteral("SQL 文件 (*.sql);;所有文件 (*)") : QStringLiteral("所有文件 (*)"));
            if (!path.isEmpty()) field->setText(path);
        });
        return field;
    }

    void addField(QGridLayout *layout, int row, int col, const QString &caption, QWidget *field)
    {
        auto *label = new QLabel(caption, this);
        label->setBuddy(field);
        layout->addWidget(label, row, col);
        layout->addWidget(field, row, col + 1);
    }

    Connection formConnection() const
    {
        return {m_client->text().trimmed(), m_host->text().trimmed(), m_port->value(),
                m_database->text().trimmed(), m_user->text().trimmed(), m_password->text(), m_workers->value()};
    }

    // 输入发生变化时要求重新分析，避免把原计划误写到新的目标库。
    void analyze()
    {
        Connection options = formConnection();
        const QString path = m_path->text().trimmed();
        if (path.isEmpty() || options.host.isEmpty() || options.schema.isEmpty() || options.user.isEmpty()) {
            QMessageBox::information(this, QStringLiteral("补全导入参数"), QStringLiteral("请选择 SQL 文件，并填写主机、数据库和用户。"));
            return;
        }
        // 清空后可重新自动查找。找到的路径交给 Session，分析、导入和重试使用同一个客户端。
        if (options.client.isEmpty()) {
            options.client = resolveClient();
            m_client->setText(options.client);
        }
        const int updated = m_session.analyze(path, m_extra->text().trimmed(), std::move(options));
        if (updated >= 0) {
            m_generation = updated;
            m_edited = false;
            render();
        }
    }

    // 覆盖仅在用户勾选并确认当前目标之后生效，具体对象仍由执行器重新检查。
    void start()
    {
        const Snapshot status = m_session.snapshot();
        if (m_edited || status.phase != Snapshot::Ready) return;
        QSet<QString> approved;
        if (m_replace->isChecked()) {
            QStringList tables;
            for (const auto &table : status.plan->tables) {
                const auto key = status.catalog.tableKey(table.name);
                if (table.problem.isEmpty() && status.catalog.tables.value(key) == QStringLiteral("InnoDB") &&
                    !status.catalog.protectedTables.contains(key)) {
                    tables.append(table.name);
                    approved.insert(table.name);
                }
            }
            const auto &dst = status.destination;
            QString text = QStringLiteral("目标 %1:%2 / %3。匹配的 %4 张已有表会在新数据核验后被替换，旧表数据会删除。")
                .arg(dst.host).arg(dst.port).arg(dst.schema).arg(tables.size());
            if (!tables.isEmpty()) text += QStringLiteral("\n\n%1").arg(tables.mid(0, 20).join(QStringLiteral("、")));
            if (QMessageBox::question(this, QStringLiteral("确认替换同名表"), text, QMessageBox::Yes | QMessageBox::Cancel,
                                      QMessageBox::Cancel) != QMessageBox::Yes) return;
        }
        m_session.start(std::move(approved), false);
        render();
    }

    // 临时预览和报告不暴露密码。写入 JSON 通过 QSaveFile 提交，失败时保留原文件。
    void saveReport()
    {
        const auto status = m_session.snapshot();
        if (!status.plan) return;
        const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("导出导入结果"),
            QStringLiteral("mysql-import.json"), QStringLiteral("JSON 文件 (*.json)"));
        if (path.isEmpty()) return;
        // QFileDialog 允许修改扩展名，显式保护用户选定的转储和补充文件。
        const QString existing = QFileInfo(path).canonicalFilePath();
        if (!existing.isEmpty() && (existing == QFileInfo(status.plan->dump.path).canonicalFilePath() ||
                                   existing == QFileInfo(status.plan->supplement.path).canonicalFilePath())) {
            QMessageBox::warning(this, QStringLiteral("无法保存结果"), QStringLiteral("请将结果保存到不同的文件。"));
            return;
        }
        QJsonArray items;
        for (qsizetype i = 0; i < status.items.size(); ++i) {
            const auto [name, type] = itemName(*status.plan, i);
            const auto &item = status.items[i];
            QJsonObject json{{QStringLiteral("name"), name}, {QStringLiteral("type"), type},
                {QStringLiteral("status"), stateText(item.state)}, {QStringLiteral("rows"), item.rows},
                {QStringLiteral("detail"), item.detail}};
            if (i < status.plan->tables.size()) json.insert(QStringLiteral("expectedRows"), status.plan->tables[i].rows);
            items.append(json);
        }
        QJsonArray notes;
        for (const auto &note : status.plan->notes) notes.append(note);
        const QJsonObject report{{QStringLiteral("source"), status.plan->dump.path},
            {QStringLiteral("host"), status.destination.host}, {QStringLiteral("port"), status.destination.port},
            {QStringLiteral("database"), status.destination.schema}, {QStringLiteral("notes"), notes},
            {QStringLiteral("message"), status.message}, {QStringLiteral("items"), items}};
        const auto data = QJsonDocument(report).toJson();
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit())
            QMessageBox::warning(this, QStringLiteral("结果保存失败"), file.errorString());
    }

    void syncForm(const Snapshot &status)
    {
        m_sync = true;
        m_path->setText(status.path);
        m_extra->setText(status.supplement);
        m_client->setText(status.destination.client);
        m_host->setText(status.destination.host);
        m_port->setValue(status.destination.port);
        m_database->setText(status.destination.schema);
        m_user->setText(status.destination.user);
        m_password->clear();
        m_workers->setValue(status.destination.workers);
        m_generation = status.generation;
        m_edited = false;
        m_sync = false;
    }

    // 按快照渲染，避免跨线程调用控件，也避免为每个 INSERT 排一个 UI 事件。
    void render()
    {
        const Snapshot status = m_session.snapshot();
        if (status.generation != 0 && status.generation != m_generation) syncForm(status);
        const bool busy = status.phase == Snapshot::Analyzing || status.phase == Snapshot::Importing;
        for (auto *field : m_controls) field->setEnabled(!busy);
        m_analyze->setEnabled(!busy);
        m_start->setEnabled(!m_edited && status.phase == Snapshot::Ready);
        m_replace->setEnabled(!m_edited && status.phase == Snapshot::Ready);
        m_stop->setEnabled(busy && !status.stopping);
        m_export->setEnabled(status.plan && !busy);
        if (!status.plan) {
            m_table->setRowCount(0);
            m_drawn.reset();
            m_retry->setEnabled(false);
            m_progress->setValue(status.scanSize > 0 ? int(1000.0 * status.scanned / status.scanSize) : 0);
            if (status.phase == Snapshot::Analyzing) {
                m_summary->setText(status.stopping ? QStringLiteral("正在停止分析…") :
                    QStringLiteral("正在分析 SQL  %1 / %2").arg(bytesText(status.scanned), bytesText(status.scanSize)));
            } else if (status.phase == Snapshot::Failed) m_summary->setText(status.message);
            else m_summary->setText(QStringLiteral("选择 SQL 文件并分析目标库。分析阶段只读取文件和数据库目录。"));
            return;
        }
        if (m_drawn != status.plan) {
            m_table->setRowCount(0);
            m_table->setRowCount(int(status.items.size()));
            for (int i = 0; i < status.items.size(); ++i) {
                const auto [name, type] = itemName(*status.plan, i);
                for (int c = 0; c < m_table->columnCount(); ++c) m_table->setItem(i, c, new QTableWidgetItem);
                m_table->item(i, 0)->setText(name);
                m_table->item(i, 0)->setToolTip(type + QLatin1Char(' ') + name);
                if (i < status.plan->tables.size()) m_table->item(i, 1)->setText(numberText(status.plan->tables[i].rows));
                else m_table->item(i, 1)->setText(QStringLiteral("—"));
            }
            m_drawn = status.plan;
        }
        int done = 0, kept = 0, failed = 0, conflicts = 0;
        qint64 published = 0, scanned = 0;
        for (int i = 0; i < status.items.size(); ++i) {
            const auto &item = status.items[i];
            const bool table = i < status.plan->tables.size();
            const QString state = item.detail.isEmpty() ? stateText(item.state) : item.detail;
            const QString amount = table && status.plan->tables[i].bytes > 0 && item.state != State::Kept
                ? QStringLiteral("%1%").arg(int(100.0 * item.bytes / status.plan->tables[i].bytes))
                : QStringLiteral("—");
            auto *progress = m_table->item(i, 2);
            if (progress->text() != amount) progress->setText(amount);
            auto *detail = m_table->item(i, 3);
            if (detail->text() != state) { detail->setText(state); detail->setToolTip(state); }
            if (item.state == State::Done) { ++done; published += item.rows; }
            else if (item.state == State::Kept) ++kept;
            else if (item.state == State::Failed) ++failed;
            if (table) {
                scanned += item.state == State::Kept ? status.plan->tables[i].bytes : item.bytes;
                conflicts += status.catalog.tables.contains(status.catalog.tableKey(status.plan->tables[i].name));
            }
        }
        m_retry->setEnabled(!m_edited && status.phase == Snapshot::Finished && done + kept < status.items.size());
        m_progress->setValue(status.plan->dataBytes > 0 ? qBound(0, int(1000.0 * scanned / status.plan->dataBytes), 1000) :
            (status.phase == Snapshot::Finished && failed == 0 ? 1000 : 0));
        if (m_edited) m_summary->setText(QStringLiteral("参数已修改，请重新分析文件。"));
        else if (status.phase == Snapshot::Ready) {
            m_summary->setText(QStringLiteral("%1 张表 · %2 行 · %3 个其他对象 · %4 张表同名 · MySQL %5")
                .arg(status.plan->tables.size()).arg(numberText(status.plan->rows)).arg(status.plan->objects.size())
                .arg(conflicts).arg(status.catalog.version));
        } else {
            QString summary = QStringLiteral("完成 %1 / %2 · 已核验 %3 行 · 保留 %4 · 失败 %5")
                .arg(done).arg(status.items.size()).arg(numberText(published)).arg(kept).arg(failed);
            if (status.stopping && busy) summary += QStringLiteral(" · 正在停止");
            if (!status.message.isEmpty()) summary += QStringLiteral("\n%1").arg(status.message);
            m_summary->setText(summary);
        }
    }

    Session &m_session;
    int m_generation = 0;
    bool m_sync = false;
    bool m_edited = false;
    std::shared_ptr<const Plan> m_drawn;
    QList<QWidget *> m_controls;
    QLineEdit *m_path, *m_extra, *m_client, *m_host, *m_database, *m_user, *m_password;
    QSpinBox *m_port, *m_workers;
    QPushButton *m_analyze, *m_start, *m_retry, *m_stop, *m_export;
    QCheckBox *m_replace;
    QLabel *m_summary;
    QProgressBar *m_progress;
    QTableWidget *m_table;
};

} // namespace
} // namespace mysqlimport

MySqlImportPlugin::MySqlImportPlugin() : m_session(std::make_unique<mysqlimport::Session>()) {}
MySqlImportPlugin::~MySqlImportPlugin() = default;

xtools::ToolInfo MySqlImportPlugin::info() const
{
    return {QStringLiteral("mysqlimport"), QStringLiteral("MySQL 并发导入"),
            {QStringLiteral("mysql"), QStringLiteral("sql"), QStringLiteral("navicat"), QStringLiteral("mysqldump"),
             QStringLiteral("数据库"), QStringLiteral("并发导入"), QStringLiteral("数据库恢复"), QStringLiteral("并行还原")},
            QStringLiteral("并行导入大型 SQL 转储，逐表核对行数，重试未完成项"), {}};
}

QWidget *MySqlImportPlugin::createPanel(QWidget *)
{
    return new mysqlimport::Panel(*m_session);
}
