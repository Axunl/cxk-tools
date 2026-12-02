// MySQL 导入插件入口。后台任务属于插件实例，宿主重建面板时可以继续看同一个任务。
#pragma once

#include "ITool.h"

#include <QObject>
#include <memory>

namespace mysqlimport { class Session; }

/// ITool 插件只提供元信息和面板工厂，不依赖宿主内部窗口或配置。
class MySqlImportPlugin : public QObject, public xtools::ITool
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID XTOOLS_ITOOL_IID)
    Q_INTERFACES(xtools::ITool)

public:
    MySqlImportPlugin();
    ~MySqlImportPlugin() override;
    int apiVersion() const override { return XTOOLS_API_VERSION; }
    xtools::ToolInfo info() const override;
    QWidget *createPanel(QWidget *parent = nullptr) override;

private:
    std::unique_ptr<mysqlimport::Session> m_session;
};
