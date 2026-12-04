#include "MySqlConnection.h"

MySqlConnection::MySqlConnection(
    const std::string& host,
    const std::string& username,
    const std::string& password,
    const std::string& database
)
{
    sql::Driver* driver = sql::mysql::get_driver_instance();

    sql::ConnectOptionsMap options;

    options["hostName"] = host;
    options["userName"] = username;
    options["password"] = password;
    options["CLIENT_FOUND_ROWS"] = true; // UPDATE 返回匹配行数，而不是实际修改行数

    connection_.reset(driver->connect(options));

    connection_->setSchema(database);
}

sql::Connection& MySqlConnection::getConnection()
{
    return *connection_;
}