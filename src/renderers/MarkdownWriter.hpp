#pragma once

#include "core/IConverter.hpp"

namespace fc {

// Phase 3B1 Markdown renderer (Format::Markdown, UTF-8 without BOM).
// Body blocks only (section header/footer blocks are ignored).
// Headings use ATX prefixes; paragraph runs keep bold/italic/
// strikethrough via **, * and ~~ markers (combined styles nest),
// and monospace-font runs (font family containing Consolas, Courier
// or "mono", case-insensitively) become `code` spans. Underline and
// color have no Markdown representation and are dropped. Runs are
// escaped only for the characters \ ` * _ [ ] (plus '|' inside
// tables). A paragraph whose runs are all monospace and which is a
// single run or contains a newline is emitted as a fenced code
// block instead. Consecutive list paragraphs become tight bullet/
// numbered lists with 2-space indent per level. Tables are GFM:
// the first row is the header row regardless of hasHeaderRow, with
// a "| --- |" separator; colspan cells put their text in the first
// covered column and leave the covered columns empty. Images
// become ![alt](sourcePath). Blocks are separated by a blank line
// and a non-empty file ends with a newline; an empty document
// writes an empty file. Known round-trip losses: hyperlinks are
// already text-only in the model, blockquotes are indistinguishable
// from italic paragraphs (the Markdown parser stores them as italic
// runs), and a "-----" horizontal-rule paragraph passes through as
// plain text. Parent directories of the output path are created.
class MarkdownWriter : public IRenderer {
public:
    Format format() const override;
    ConvertResult render(const Document& doc, const std::string& outputPath,
                           const ConversionOptions& opts,
                           const ConversionContext& ctx) override;
};

} // namespace fc
