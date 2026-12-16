#pragma once

// Excel number-format rendering (Phase 2E), shared by the .xlsx reader
// now and by future spreadsheet writers. Converts a numeric cell value
// to the display text Excel would show, for the supported subset of
// Excel number formats documented in ExcelNumberFormat.cpp.

#include <map>
#include <string>

namespace fc {

// Formats `value` with the Excel built-in format `numFmtId`, or with
// `customFormats[numFmtId]` when present (custom formats usually have
// ids >= 164). `date1904` selects the 1904 date system (epoch
// 1904-01-01) instead of the 1900 system (epoch 1899-12-30, which
// uniformly accepts the conventional 1900 leap-year-bug shift for
// Jan/Feb 1900 serials 1..59).
std::string formatExcelNumber(double value, int numFmtId,
                              const std::map<int, std::string>& customFormats,
                              bool date1904);

// True when the format resolved for `numFmtId` (custom first, then
// built-in) is a date/time format rather than a numeric one.
bool isDateFormatId(int numFmtId,
                    const std::map<int, std::string>& customFormats);

} // namespace fc
