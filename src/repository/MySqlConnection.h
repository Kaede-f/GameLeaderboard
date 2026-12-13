#pragma once

#include <mysql/jdbc.h>
#include <memory>
#include <string>
#include <optional>

struct MySqlConnectionTimeouts {
    int connectSeconds = 3;
    int readSeconds = 3;
    int writeSeconds = 3;
};

class MySqlConnection {
public:
    // Existing four-argument callers retain their original driver defaults.
    // Worker supplies explicit per-connection timeouts; no global configuration.
    MySqlConnection(
        const std::string& host,
        const std::string& username,
        const std::string& password,
        const std::string& database,
        std::optional<MySqlConnectionTimeouts> timeouts = std::nullopt
    );

    sql::Connection& getConnection();

    // A local permission-to-reuse flag, not a network health probe.
    bool isUsable() const noexcept { return usable_; }

    MySqlConnection(const MySqlConnection&) = delete;
    MySqlConnection& operator=(const MySqlConnection&) = delete;
    MySqlConnection(MySqlConnection&&) = delete;
    MySqlConnection& operator=(MySqlConnection&&) = delete;

private:
    friend class MySqlTransaction;
    void claimTransaction();
    void releaseTransaction() noexcept;
    void invalidate() noexcept;

    std::unique_ptr<sql::Connection> connection_;
    bool transactionOwned_ = false;
    bool usable_ = true;
};
