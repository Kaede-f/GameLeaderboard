#include "MySqlConnection.h"

#include <cstdio>
#include <stdexcept>

MySqlConnection::MySqlConnection(
    const std::string& host,
    const std::string& username,
    const std::string& password,
    const std::string& database,
    std::optional<MySqlConnectionTimeouts> timeouts
)
{
    sql::Driver* driver = sql::mysql::get_driver_instance();

    sql::ConnectOptionsMap options;

    options["hostName"] = host;
    options["userName"] = username;
    options["password"] = password;
    options["CLIENT_FOUND_ROWS"] = true; // UPDATE 返回匹配行数，而不是实际修改行数
    if (timeouts)
    {
        if (timeouts->connectSeconds <= 0 || timeouts->readSeconds <= 0 || timeouts->writeSeconds <= 0)
            throw std::invalid_argument("MySQL timeouts must be positive");
        options["OPT_CONNECT_TIMEOUT"] = timeouts->connectSeconds;
        options["OPT_READ_TIMEOUT"] = timeouts->readSeconds;
        options["OPT_WRITE_TIMEOUT"] = timeouts->writeSeconds;
    }
    // Connector/C++ / libmysql default to reconnect=false. Never enable automatic
    // reconnection: a replacement session cannot continue this transaction.

    connection_.reset(driver->connect(options));

    connection_->setSchema(database);
}

sql::Connection& MySqlConnection::getConnection()
{
    if (!usable_)
        throw std::runtime_error("MySQL connection is invalid and cannot be reused");
    return *connection_;
}

void MySqlConnection::claimTransaction()
{
    getConnection();
    if (transactionOwned_)
        throw std::logic_error("MySQL connection already has a transaction owner");
    transactionOwned_ = true;
}

void MySqlConnection::releaseTransaction() noexcept
{
    transactionOwned_ = false;
}

void MySqlConnection::invalidate() noexcept
{
    usable_ = false; // Reject wrapper access even if the best-effort close fails.
    transactionOwned_ = false;
    try
    {
        connection_->close(); // Never enable autocommit during uncertain cleanup.
    }
    catch (...)
    {
        std::fputs("[transaction] invalidated connection close failed; reuse forbidden\n", stderr);
    }
}
