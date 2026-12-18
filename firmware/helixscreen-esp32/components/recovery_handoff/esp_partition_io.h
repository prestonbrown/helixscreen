// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// An esp_partition as the ota::PartitionIo that ota::HeaderLastWriter writes through: the
// HelixScreen app's asset partition and the recovery app's ota_0. Header-only, so it needs the
// repository's include/ from the component that uses it (both apps have it).

#include "esp_err.h"
#include "esp_partition.h"
#include "system/ota_update.h"

#include <string>

namespace helix::esp {

/// Flash erases in sectors of this size; HeaderLastWriter holds back the first one.
inline constexpr std::size_t kFlashSectorBytes = 4096;

class EspPartitionIo final : public ota::PartitionIo {
  public:
    explicit EspPartitionIo(const esp_partition_t* partition) : partition_(partition) {}

    std::uint64_t size() const override {
        return partition_->size;
    }
    bool erase(std::uint64_t offset, std::uint64_t len, std::string& error) override {
        const esp_err_t err = esp_partition_erase_range(partition_, offset, len);
        if (err != ESP_OK)
            error = std::string("esp_partition_erase_range: ") + esp_err_to_name(err);
        return err == ESP_OK;
    }
    bool write(std::uint64_t offset, const std::uint8_t* data, std::size_t len,
               std::string& error) override {
        const esp_err_t err = esp_partition_write(partition_, offset, data, len);
        if (err != ESP_OK)
            error = std::string("esp_partition_write: ") + esp_err_to_name(err);
        return err == ESP_OK;
    }

  private:
    const esp_partition_t* partition_;
};

} // namespace helix::esp
