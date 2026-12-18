// SPDX-License-Identifier: GPL-3.0-or-later
import { defineStore } from 'pinia'
import { computed, ref } from 'vue'
import { api } from '@/services/api'
import { knownVersions, type ReleaseIndex } from '../../../telemetry-worker/src/release_index'

/**
 * The release index, read once per page load. Until it arrives, or when it cannot be read,
 * `known` is null and every version is treated as released.
 */
export const useReleasesStore = defineStore('releases', () => {
  const index = ref<ReleaseIndex | null>(null)
  let started = false

  async function load() {
    if (started) return
    started = true
    try {
      index.value = await api.getReleaseIndex()
    } catch (e) {
      console.warn(`[releases] ${new Date().toISOString()} index not loaded: ${e instanceof Error ? e.message : e}`)
    }
  }

  const known = computed(() => knownVersions(index.value))

  return { index, known, load }
})
