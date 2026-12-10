#pragma once

#include "ITransaction.h"
#include "MySqlConnection.h"

// One object represents one transaction attempt. Use a new object for the next
// transaction on a healthy connection. The connection must outlive this object.
class MySqlTransaction : public ITransaction
{
public:
	explicit MySqlTransaction(MySqlConnection& db);
    ~MySqlTransaction() noexcept override;

	void begin(TransactionIsolation isolation = TransactionIsolation::Default) override;
	void commit() override;
	void rollback() override;
    TransactionState state() const noexcept override { return state_; }

    MySqlTransaction(const MySqlTransaction&) = delete;
    MySqlTransaction& operator=(const MySqlTransaction&) = delete;
    MySqlTransaction(MySqlTransaction&&) = delete;
    MySqlTransaction& operator=(MySqlTransaction&&) = delete;

private:
    void requireActive() const;
    bool serverAutoCommit();
    void setAutoCommitChecked(bool enabled);
    sql::enum_transaction_isolation serverIsolation();
    void setIsolationChecked(sql::enum_transaction_isolation isolation);
    void restoreConnectionState();
	MySqlConnection& db_;
    TransactionState state_ = TransactionState::Idle;
    sql::enum_transaction_isolation originalIsolation_ = sql::TRANSACTION_NONE;
    bool restoreIsolation_ = false;
};
