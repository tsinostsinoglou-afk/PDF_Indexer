#pragma once

#include "types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace docvault {

// Optionally calls Google Gemini or OpenAI API via WinHTTP to cleanly extract
// doc_type, issue_date (YYYY-MM-DD), vendor, doc_number, items, and handwritten notes.
// Returns true on success; on failure leaves offline fields intact and sets out_error.
bool enhance_document_with_ai(
    const AppSettings& settings,
    const std::vector<uint8_t>& first_page_png,
    DocumentRecord& doc,
    std::string& out_error);

} // namespace docvault
