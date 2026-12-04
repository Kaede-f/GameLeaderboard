#include <mysql/jdbc.h>

#include <cstdlib>
#include <iostream>

int main()
{
    auto* driver = sql::mysql::get_mysql_driver_instance();
    if (driver == nullptr)
    {
        std::cerr << "MySQL Connector/C++ Classic driver initialization failed.\n";
        return EXIT_FAILURE;
    }

    std::cout << "MySQL Connector/C++ Classic API "
              << driver->getMajorVersion() << '.' << driver->getMinorVersion()
              << '.' << driver->getPatchVersion()
              << ": compile/link check passed; no database connection attempted.\n";
    return EXIT_SUCCESS;
}
