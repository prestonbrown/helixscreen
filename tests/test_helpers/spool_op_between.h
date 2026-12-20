// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "spool_change.h"

namespace helix::test {

/// The operation a form staged from @p before to @p after by hand stands for: the control that
/// would have made that link change names it in production.
inline ui::SpoolOp op_between(const SlotInfo& before, const SlotInfo& after) {
    return spool_link_of(before) == spool_link_of(after) ? ui::SpoolOp::Edit
           : has_tracked_spool(after)                    ? ui::SpoolOp::Take
                                                         : ui::SpoolOp::Unlink;
}

} // namespace helix::test
