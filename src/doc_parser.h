#pragma once

#include "types.h"

namespace docvault {

// Offline heuristic parser for Greek & English invoices, GRNs, and technician visit receipts.
// Populates doc_type, issue_date (YYYY-MM-DD), vendor, doc_number, and items.
void parse_document_offline(DocumentRecord& doc);

} // namespace docvault
