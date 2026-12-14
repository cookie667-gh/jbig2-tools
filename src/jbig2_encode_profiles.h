#pragma once

#include "jbig2_c_api.h"
#include "jbig2_core.h"

namespace jbig2::detail {

inline LosslessEncodeOptions OptionsFromFlags(int flags) {
    LosslessEncodeOptions opts;
    opts.adaptive_templates = (flags & JBIG2_FLAG_AT_TUNING) != 0;
    const bool fast = (flags & JBIG2_FLAG_FAST) != 0;
    const bool symbol = (flags & JBIG2_FLAG_SYMBOL) != 0;
    const bool lossy = (flags & JBIG2_FLAG_LOSSY_SAFE) != 0;
    const bool halftone = (flags & JBIG2_FLAG_HALFTONE) != 0;
    opts.symbol_coding = !fast && (symbol || lossy || !halftone);
    opts.lossy_symbol = !fast && lossy;
    opts.halftone_coding = !fast && halftone;
    return opts;
}

} // namespace jbig2::detail
