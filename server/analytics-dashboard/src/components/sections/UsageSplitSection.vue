<template>
  <DashSection title="Feature reach by platform or model" :loading="loading" :error="error">
    <div class="usage-split-picker">
      <button v-for="s in SPLITS" :key="s.by" :class="{ active: split === s.by }" @click="split = s.by">{{ s.label }}</button>
    </div>
    <template v-if="data">
      <ChartCaption :text="`Share of each group's eligible devices that used the feature, ${span}. Greyed: under ${MIN_ELIGIBLE} eligible devices.`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <NoData v-else-if="!data.split || data.features.length === 0" :era="data" />
      <div v-else class="table-wrapper">
        <table class="data-table">
          <thead>
            <tr>
              <th>Feature</th>
              <th v-for="g in data.split.groups" :key="g.name" :title="`${g.eligible} eligible devices`">
                {{ g.name }}<br /><span class="usage-split-n">n={{ g.eligible }}</span>
              </th>
            </tr>
          </thead>
          <tbody>
            <tr v-for="f in data.features" :key="f.key">
              <td>{{ f.label }}</td>
              <td
                v-for="g in data.split.groups"
                :key="g.name"
                class="mono usage-split-cell"
                :class="{ 'usage-split-muted': reachCell(data.split, f.key, g.name).muted }"
                :style="{ '--usage-split-strength': reachCell(data.split, f.key, g.name).strength }"
              >
                {{ reachCell(data.split, f.key, g.name).text }}
              </td>
            </tr>
          </tbody>
        </table>
      </div>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed, ref } from 'vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DashSection from '@/components/DashSection.vue'
import DeltaEraWaiting from '@/components/DeltaEraWaiting.vue'
import NoData from '@/components/NoData.vue'
import { useLoaded } from '@/composables/useLoaded'
import { api } from '@/services/api'
import { useFiltersStore } from '@/stores/filters'
import { rangeLabel } from '@/utils/format'
import { MIN_ELIGIBLE, reachCell } from '@/utils/usage'

const SPLITS = [
  { by: 'platform', label: 'Platform' },
  { by: 'model', label: 'Printer model' },
] as const

const filters = useFiltersStore()
const split = ref<'platform' | 'model'>('platform')
const span = computed(() => rangeLabel(filters.range))
const { data, loading, error } = useLoaded(
  (qs: string) => api.getUsageFeatures(qs),
  () => `${filters.queryString}&split=${split.value}`,
)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
</script>

<style scoped>
.usage-split-picker {
  display: flex;
  gap: 4px;
  margin-bottom: 12px;
}

.usage-split-picker button {
  padding: 4px 12px;
  border: 1px solid var(--border);
  border-radius: 6px;
  background: var(--bg-card);
  color: var(--text-secondary);
  cursor: pointer;
  font-size: 13px;
}

.usage-split-picker button.active {
  color: var(--accent-blue);
  border-color: var(--accent-blue);
}

.usage-split-n {
  font-weight: 400;
  font-size: 11px;
  color: var(--text-secondary);
}

.usage-split-cell {
  background: color-mix(in srgb, var(--accent-blue) calc(var(--usage-split-strength) * 70%), transparent);
}

.usage-split-muted {
  opacity: 0.4;
}
</style>
