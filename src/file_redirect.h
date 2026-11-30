#pragma once

#include "common.h"

namespace tml::file_redirect {

struct RedirectRule {
    std::string name;
    std::wstring looseDir; // If non-empty: mirrors relative / exe-relative files here
    std::wstring matchPattern; // Wildcard match against normalized path
    std::wstring toPath;       // Exact replacement path
    std::wstring replaceDir;   // Replacement directory (keeps filename)
};

void Configure(
    const std::vector<RedirectRule>& rules,
    bool traceFileOpens,
    const std::string& traceFilter);

void Shutdown();

} // namespace tml::file_redirect
