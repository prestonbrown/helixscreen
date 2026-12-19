// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_source.h"

#include "spool_source_registry.h"
#include "spool_source_spoolman.h"
#include "spool_tag_controller.h"

namespace helix {

std::shared_ptr<ISpoolSource> current_spool_source() {
    switch (spool_tags::spool_source_kind()) {
    case SpoolSourceKind::Spoolman:
        return std::make_shared<SpoolmanSpoolSource>();
    case SpoolSourceKind::Registry:
        return registry_spool_source();
    case SpoolSourceKind::None:
        break;
    }
    return nullptr;
}

} // namespace helix
