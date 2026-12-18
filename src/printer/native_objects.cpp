// SPDX-License-Identifier: GPL-3.0-or-later
#include "native_objects.h"

#include "spool_tag_controller.h"
#include "standalone_dryer.h"

namespace helix::native_objects {

bool handled_natively(std::string_view object) {
    return standalone_dryer::StandaloneDryerRegistry::instance().handled_natively(object) ||
           spool_tags::controller().handled_natively(object);
}

} // namespace helix::native_objects
