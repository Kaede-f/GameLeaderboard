cmake_minimum_required(VERSION 3.24)

# Enable Hot Reload for MSVC compilers if supported.
if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<CXX_COMPILER_ID:MSVC>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/CMakeLocalEnvironment.cmake" OPTIONAL)
project(GameLeaderboard LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8)
endif()

find_package(mysql-concpp CONFIG REQUIRED)
find_package(hiredis CONFIG REQUIRED)
find_package(httplib CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
if(TARGET mysql::concpp-jdbc-static)
    set(GAMELEADERBOARD_MYSQL_TARGET mysql::concpp-jdbc-static)
elseif(TARGET mysql::concpp-jdbc)
    set(GAMELEADERBOARD_MYSQL_TARGET mysql::concpp-jdbc)
else()
    message(FATAL_ERROR "MySQL Connector/C++ Classic API is required; enable the vcpkg jdbc feature.")
endif()

add_executable(GameLeaderboard
  src/main.cpp
  src/common/TimeRules.h
  src/service/OutboxWorker.h
  src/service/OutboxWorker.cpp
  src/service/MySqlRedisOutboxSession.h
  src/service/MySqlRedisOutboxSession.cpp
  src/cache/RedisConnection.cpp
  src/cache/RedisConnection.h
  src/repository/ILeaderboardRepository.h
  src/repository/RedisLeaderboardRepository.h
  src/repository/RedisLeaderboardRepository.cpp
  src/model/OutboxEvent.h
  src/repository/IOutboxRepository.h
  src/repository/MySqlOutboxRepository.h
  src/repository/MySqlOutboxRepository.cpp
  src/service/RankCalculator.cpp
  src/service/RankingEncoder.cpp
  src/repository/MySqlConnection.cpp
  src/repository/MySqlConnection.h
  src/repository/MySqlTransaction.cpp
  src/repository/MySqlTransaction.h
  src/repository/ITransaction.h
  src/repository/TransactionGuard.cpp
  src/repository/TransactionGuard.h
  src/repository/MySqlPlayerRepository.cpp
  src/repository/MySqlSeasonRepository.cpp
  src/repository/MySqlMatchSettlementRepository.cpp
  src/repository/MySqlMatchSettlementRepository.h
  src/repository/IMatchSettlementRepository.h
  src/model/MatchSettlement.h
  src/repository/MySqlSeasonRepository.h
  src/repository/ISeasonRepository.h
  src/model/Season.h
  src/service/SettlementService.cpp
  src/service/SettlementService.h
)

target_include_directories(GameLeaderboard PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(GameLeaderboard PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET} hiredis::hiredis)

enable_testing()

# Standalone HTTP entry; deliberately has no database/Redis business linkage.
add_library(GameLeaderboardHealth STATIC src/http/HealthHandler.cpp)
target_include_directories(GameLeaderboardHealth PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(GameLeaderboardHealth PUBLIC httplib::httplib nlohmann_json::nlohmann_json)

add_executable(GameLeaderboardHttp src/http/main.cpp)
target_link_libraries(GameLeaderboardHttp PRIVATE GameLeaderboardHealth)

add_executable(HttpHealthTest tests/HttpHealthTest.cpp)
target_link_libraries(HttpHealthTest PRIVATE GameLeaderboardHealth)
add_test(NAME HttpHealthTest COMMAND HttpHealthTest)
set_tests_properties(HttpHealthTest PROPERTIES LABELS "integration;http;no_database" TIMEOUT 20)

add_executable(RankCalculatorTest
    tests/RankCalculatorTest.cpp
    src/service/RankCalculator.cpp
)

target_include_directories(RankCalculatorTest
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

add_test(NAME RankCalculatorTest
    COMMAND RankCalculatorTest
)

# Bound regressions in the INT_MAX season-inheritance cases.
set_tests_properties(RankCalculatorTest PROPERTIES TIMEOUT 10)

add_executable(RankingEncoderTest
    tests/RankingEncoderTest.cpp
    src/service/RankingEncoder.cpp
)

target_include_directories(RankingEncoderTest
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

add_test(NAME RankingEncoderTest COMMAND RankingEncoderTest)
set_tests_properties(RankingEncoderTest PROPERTIES TIMEOUT 10)

# Only initializes the driver and reports its version; never opens a connection.
add_executable(MySqlConnectorSmoke tests/MySqlConnectorSmoke.cpp)
target_link_libraries(MySqlConnectorSmoke PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlConnectorSmoke COMMAND MySqlConnectorSmoke)
set_tests_properties(MySqlConnectorSmoke PROPERTIES TIMEOUT 10)

set_tests_properties(RankCalculatorTest RankingEncoderTest PROPERTIES LABELS "unit")
set_tests_properties(MySqlConnectorSmoke PROPERTIES LABELS "smoke;no_database")

# Runtime configuration only; AUTH (if configured) and PING never modify keys.
add_executable(RedisConnectorSmoke tests/RedisConnectorSmoke.cpp)
target_link_libraries(RedisConnectorSmoke PRIVATE hiredis::hiredis)
add_test(NAME RedisConnectorSmoke COMMAND RedisConnectorSmoke)
set_tests_properties(RedisConnectorSmoke PROPERTIES
    LABELS "integration;redis;smoke" SKIP_RETURN_CODE 77 TIMEOUT 20)

add_executable(RedisConnectionIntegrationTest
    tests/RedisConnectionIntegrationTest.cpp
    src/cache/RedisConnection.cpp)
target_include_directories(RedisConnectionIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(RedisConnectionIntegrationTest PRIVATE hiredis::hiredis)
add_test(NAME RedisConnectionIntegrationTest COMMAND RedisConnectionIntegrationTest)
set_tests_properties(RedisConnectionIntegrationTest PROPERTIES
    LABELS "integration;redis;connection" SKIP_RETURN_CODE 77 TIMEOUT 60)

add_executable(MySqlOutboxRepositoryIntegrationTest
    tests/MySqlOutboxRepositoryIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlOutboxRepository.cpp
    src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp
    src/service/RankingEncoder.cpp)
target_include_directories(MySqlOutboxRepositoryIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlOutboxRepositoryIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlOutboxRepositoryIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlOutboxRepositoryIntegrationTest COMMAND MySqlOutboxRepositoryIntegrationTest)
set_tests_properties(MySqlOutboxRepositoryIntegrationTest PROPERTIES
    LABELS "integration;mysql;outbox" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(SeasonDurationMigrationIntegrationTest
    tests/SeasonDurationMigrationIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlSeasonRepository.cpp)
target_include_directories(SeasonDurationMigrationIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(SeasonDurationMigrationIntegrationTest PRIVATE
    GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql"
    GL_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
target_link_libraries(SeasonDurationMigrationIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME SeasonDurationMigrationIntegrationTest COMMAND SeasonDurationMigrationIntegrationTest)
set_tests_properties(SeasonDurationMigrationIntegrationTest PROPERTIES
    LABELS "integration;mysql;migration;duration" SKIP_RETURN_CODE 77 TIMEOUT 120
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

# Credentials are read only at test runtime; compile the unchanged real sources.
add_executable(MySqlPlayerRepositoryIntegrationTest
    tests/MySqlPlayerRepositoryIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlPlayerRepository.cpp)
target_include_directories(MySqlPlayerRepositoryIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlPlayerRepositoryIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlPlayerRepositoryIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlIntegrationSafetyTest COMMAND MySqlPlayerRepositoryIntegrationTest --check-safety)
set_tests_properties(MySqlIntegrationSafetyTest PROPERTIES LABELS "unit;no_database" TIMEOUT 10)
add_test(NAME MySqlPlayerRepositoryIntegrationTest COMMAND MySqlPlayerRepositoryIntegrationTest)
set_tests_properties(MySqlPlayerRepositoryIntegrationTest PROPERTIES
    LABELS "integration;mysql" SKIP_RETURN_CODE 77 TIMEOUT 120
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(MySqlSeasonRepositoryIntegrationTest
    tests/MySqlSeasonRepositoryIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlSeasonRepository.cpp)
target_include_directories(MySqlSeasonRepositoryIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlSeasonRepositoryIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlSeasonRepositoryIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlSeasonRepositoryIntegrationTest COMMAND MySqlSeasonRepositoryIntegrationTest)
set_tests_properties(MySqlSeasonRepositoryIntegrationTest PROPERTIES
    LABELS "integration;mysql;season" SKIP_RETURN_CODE 77 TIMEOUT 120
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(SettlementServiceTest
    tests/SettlementServiceTest.cpp
    src/service/SettlementService.cpp
    src/repository/TransactionGuard.cpp
    src/service/RankCalculator.cpp
    src/service/RankingEncoder.cpp)
target_include_directories(SettlementServiceTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME SettlementServiceTest COMMAND SettlementServiceTest)
set_tests_properties(SettlementServiceTest PROPERTIES LABELS "unit;no_database;settlement" TIMEOUT 20)

add_executable(SettlementServiceMySqlIntegrationTest
    tests/SettlementServiceMySqlIntegrationTest.cpp
    src/service/SettlementService.cpp
    src/service/RankCalculator.cpp
    src/service/RankingEncoder.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlPlayerRepository.cpp
    src/repository/MySqlOutboxRepository.cpp
    src/repository/MySqlMatchSettlementRepository.cpp
    src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp
    src/repository/MySqlSeasonRepository.cpp)
target_include_directories(SettlementServiceMySqlIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(SettlementServiceMySqlIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(SettlementServiceMySqlIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME SettlementServiceMySqlIntegrationTest COMMAND SettlementServiceMySqlIntegrationTest)
set_tests_properties(SettlementServiceMySqlIntegrationTest PROPERTIES
    LABELS "integration;mysql;settlement" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

# Creates separate fresh/legacy fixture schemas; never migrates a caller's database.
add_executable(MatchSettlementsMigrationIntegrationTest
    tests/MatchSettlementsMigrationIntegrationTest.cpp)
target_include_directories(MatchSettlementsMigrationIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MatchSettlementsMigrationIntegrationTest PRIVATE
    GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql"
    GL_FIXTURE_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
target_link_libraries(MatchSettlementsMigrationIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MatchSettlementsMigrationIntegrationTest COMMAND MatchSettlementsMigrationIntegrationTest)
set_tests_properties(MatchSettlementsMigrationIntegrationTest PROPERTIES
    LABELS "integration;mysql;migration" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(MySqlMatchSettlementRepositoryIntegrationTest
    tests/MySqlMatchSettlementRepositoryIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlMatchSettlementRepository.cpp)
target_include_directories(MySqlMatchSettlementRepositoryIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlMatchSettlementRepositoryIntegrationTest PRIVATE
    GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlMatchSettlementRepositoryIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlMatchSettlementRepositoryIntegrationTest COMMAND MySqlMatchSettlementRepositoryIntegrationTest)
set_tests_properties(MySqlMatchSettlementRepositoryIntegrationTest PROPERTIES
    LABELS "integration;mysql;settlement;history" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(TransactionGuardTest tests/TransactionGuardTest.cpp src/repository/TransactionGuard.cpp)
target_include_directories(TransactionGuardTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME TransactionGuardTest COMMAND TransactionGuardTest)
set_tests_properties(TransactionGuardTest PROPERTIES LABELS "unit;no_database;transaction" TIMEOUT 10)

add_executable(MySqlTransactionIntegrationTest
    tests/MySqlTransactionIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp
    src/repository/MySqlPlayerRepository.cpp
    src/repository/MySqlMatchSettlementRepository.cpp)
target_include_directories(MySqlTransactionIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlTransactionIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlTransactionIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET})
add_test(NAME MySqlTransactionIntegrationTest COMMAND MySqlTransactionIntegrationTest)
set_tests_properties(MySqlTransactionIntegrationTest PROPERTIES
    LABELS "integration;mysql;transaction" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

find_package(Threads REQUIRED)

add_executable(CrossStorageReliabilityTest
    tests/CrossStorageReliabilityTest.cpp
    src/service/SettlementService.cpp src/service/RankCalculator.cpp
    src/service/RankingEncoder.cpp src/service/OutboxWorker.cpp
    src/service/MySqlRedisOutboxSession.cpp src/cache/RedisConnection.cpp
    src/repository/MySqlConnection.cpp src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp src/repository/MySqlPlayerRepository.cpp
    src/repository/MySqlSeasonRepository.cpp src/repository/MySqlMatchSettlementRepository.cpp
    src/repository/MySqlOutboxRepository.cpp src/repository/RedisLeaderboardRepository.cpp)
target_include_directories(CrossStorageReliabilityTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(CrossStorageReliabilityTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(CrossStorageReliabilityTest PRIVATE
    hiredis::hiredis ${GAMELEADERBOARD_MYSQL_TARGET} Threads::Threads)
# Keep evidence separate per build tree; callers may archive each acceptance run.
set(GL_CROSS_STORAGE_EVIDENCE_FILE "${CMAKE_CURRENT_BINARY_DIR}/validation/cross-storage-evidence.jsonl"
    CACHE FILEPATH "Cross-storage integration test evidence output")
add_test(NAME CrossStorageReliabilityTest COMMAND CrossStorageReliabilityTest
    --evidence-file "${GL_CROSS_STORAGE_EVIDENCE_FILE}")
set_tests_properties(CrossStorageReliabilityTest PROPERTIES
    LABELS "integration;mysql;redis;outbox;reliability" SKIP_RETURN_CODE 77 TIMEOUT 600
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)
target_link_libraries(GameLeaderboard PRIVATE Threads::Threads)
add_executable(OutboxWorkerTest tests/OutboxWorkerTest.cpp src/service/OutboxWorker.cpp)
target_include_directories(OutboxWorkerTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(OutboxWorkerTest PRIVATE hiredis::hiredis ${GAMELEADERBOARD_MYSQL_TARGET} Threads::Threads)
add_test(NAME OutboxWorkerTest COMMAND OutboxWorkerTest)
set_tests_properties(OutboxWorkerTest PROPERTIES LABELS "unit;no_database;outbox;worker" TIMEOUT 60)

add_executable(OutboxWorkerIntegrationTest
    tests/OutboxWorkerIntegrationTest.cpp src/service/OutboxWorker.cpp
    src/service/MySqlRedisOutboxSession.cpp src/cache/RedisConnection.cpp
    src/repository/MySqlConnection.cpp src/repository/MySqlOutboxRepository.cpp
    src/repository/RedisLeaderboardRepository.cpp src/service/RankingEncoder.cpp)
target_include_directories(OutboxWorkerIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(OutboxWorkerIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(OutboxWorkerIntegrationTest PRIVATE hiredis::hiredis ${GAMELEADERBOARD_MYSQL_TARGET} Threads::Threads)
add_test(NAME OutboxWorkerIntegrationTest COMMAND OutboxWorkerIntegrationTest)
set_tests_properties(OutboxWorkerIntegrationTest PROPERTIES
    LABELS "integration;mysql;redis;outbox;worker" SKIP_RETURN_CODE 77 TIMEOUT 180
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)
add_executable(RedisLeaderboardRepositoryIntegrationTest
    tests/RedisLeaderboardRepositoryIntegrationTest.cpp
    src/cache/RedisConnection.cpp
    src/repository/RedisLeaderboardRepository.cpp
    src/service/RankingEncoder.cpp)
target_include_directories(RedisLeaderboardRepositoryIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(RedisLeaderboardRepositoryIntegrationTest PRIVATE hiredis::hiredis Threads::Threads)
add_test(NAME RedisLeaderboardRepositoryIntegrationTest COMMAND RedisLeaderboardRepositoryIntegrationTest)
set_tests_properties(RedisLeaderboardRepositoryIntegrationTest PROPERTIES
    LABELS "integration;redis;leaderboard" SKIP_RETURN_CODE 77 TIMEOUT 60)

add_executable(MySqlLockingReadIntegrationTest
    tests/MySqlLockingReadIntegrationTest.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp
    src/repository/MySqlPlayerRepository.cpp
    src/repository/MySqlMatchSettlementRepository.cpp)
target_include_directories(MySqlLockingReadIntegrationTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(MySqlLockingReadIntegrationTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(MySqlLockingReadIntegrationTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET} Threads::Threads)
add_test(NAME MySqlLockingReadIntegrationTest COMMAND MySqlLockingReadIntegrationTest)
set_tests_properties(MySqlLockingReadIntegrationTest PROPERTIES
    LABELS "integration;mysql;locking" SKIP_RETURN_CODE 77 TIMEOUT 90
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)

add_executable(SettlementReliabilityMySqlTest
    tests/SettlementReliabilityMySqlTest.cpp
    src/service/SettlementService.cpp
    src/service/RankCalculator.cpp
    src/service/RankingEncoder.cpp
    src/repository/MySqlConnection.cpp
    src/repository/MySqlTransaction.cpp
    src/repository/TransactionGuard.cpp
    src/repository/MySqlPlayerRepository.cpp
    src/repository/MySqlOutboxRepository.cpp
    src/repository/MySqlSeasonRepository.cpp
    src/repository/MySqlMatchSettlementRepository.cpp)
target_include_directories(SettlementReliabilityMySqlTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(SettlementReliabilityMySqlTest PRIVATE GL_SQL_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/sql")
target_link_libraries(SettlementReliabilityMySqlTest PRIVATE ${GAMELEADERBOARD_MYSQL_TARGET} Threads::Threads)
add_test(NAME SettlementReliabilityMySqlTest COMMAND SettlementReliabilityMySqlTest)
set_tests_properties(SettlementReliabilityMySqlTest PROPERTIES
    LABELS "integration;mysql;settlement;reliability" SKIP_RETURN_CODE 77 TIMEOUT 120
    RESOURCE_LOCK gl004_mysql RUN_SERIAL TRUE)
