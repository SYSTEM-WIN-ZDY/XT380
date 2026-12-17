#pragma once
// Product-only boot hook. The provider does not reference this header/symbol.
bool xj380_wsod_start();
bool xj380_wsod_ready();
extern "C" void serial_crash_record(const char *data, __SIZE_TYPE__ length);
