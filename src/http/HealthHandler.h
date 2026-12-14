#pragma once

#include <httplib.h>

// Process liveness only; does not query MySQL/Redis or assert storage readiness.
void registerHealthHandler(httplib::Server& server);
