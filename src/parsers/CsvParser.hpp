#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B1 CSV parser (Format::Csv): RFC 4180 state machine over
// the text decoded with the shared TextDecode helpers (BOMs and
// UTF-16/Windows-1252 handling match TextParser). Quoted fields
// support "" escapes and embedded commas/newlines; rows break on
// CRLF or LF (a lone CR also breaks, leniently). An unclosed quote
// at EOF is accepted with the field taken as-is. The result is one
// section holding one Table (hasHeaderRow=true) whose rows are
// padded to the widest row with empty cells; each cell is a single
// Paragraph with a single run holding the raw field text. An empty
// file yields a section with no blocks.
class CsvParser : public IParser {
public:
    Format format() const override;
    ConvertResult parse(const std::string& inputPath, Document& out,
                          const ConversionContext& ctx) override;
};

} // namespace fc
