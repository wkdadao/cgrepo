#pragma once

#include "risk/types.hpp"

namespace risk {
Report run_live(const Sources& sources, const Options& options = {});
Report run_replay(const Journal& journal, const Options& options = {});
} // namespace risk
