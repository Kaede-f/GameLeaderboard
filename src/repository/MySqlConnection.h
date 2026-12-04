#pragma once

#include <mysql/jdbc.h>
#include <memory>
#include <string>

class MySqlConnection {
public:
    MySqlConnection(
        const std::string& host,
        const std::string& username,
        const std::string& password,
        const std::string& database
    );

    sql::Connection& getConnection();

private:
    std::unique_ptr<sql::Connection> connection_;
};