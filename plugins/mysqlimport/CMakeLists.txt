# MySQL 导入通过用户机器上的 CLI 执行，跨平台构建无需 QtSql 驱动或数据库客户端库。
find_package(Threads REQUIRED)
xtools_add_plugin(mysqlimport SOURCES
    MySqlImportTool.cpp MySqlImportTool.h
    ClientLocator.cpp ClientLocator.h
    DumpPlan.cpp DumpPlan.h
    ImportRunner.cpp ImportRunner.h
)
target_link_libraries(mysqlimport PRIVATE Threads::Threads)
