<template>
  <DashSection title="Days to first use" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`How long after a device's first telemetry day it first used each feature, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <details class="usage-first-use-help">
          <summary>How to read this</summary>
          <p>Median days from a device's first telemetry day to its first use of a feature.</p>
          <ul>
            <li>Days is the median.</li>
            <li>Spread is the 25th to 75th percentile.</li>
            <li>Each device counts once per feature, at its earliest first use.</li>
            <li>Only first uses reported in the range appear, so the longest waits are undercounted.</li>
            <li>Rows under {{ MIN_ELIGIBLE }} devices are grayed out.</li>
            <li>A feature nobody first used in the range is missing.</li>
            <li>Blank until clients that report first use have sent data.</li>
          </ul>
        </details>
        <NoData v-if="data.features.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Feature</th>
                <th>Devices</th>
                <th>Median days</th>
                <th>Spread (p25 to p75)</th>
              </tr>
            </thead>
            <tbody>
              <template v-for="g in groups" :key="g.area">
                <tr class="usage-first-use-area">
                  <td colspan="4">{{ g.area }}</td>
                </tr>
                <tr v-for="f in g.rows" :key="f.key" :class="{ 'usage-first-use-muted': f.devices < MIN_ELIGIBLE }">
                  <td>{{ f.label }}</td>
                  <td class="mono">{{ f.devices.toLocaleString() }}</td>
                  <td class="mono">{{ days(f.median) }}</td>
                  <td class="mono">{{ days(f.p25) }} to {{ days(f.p75) }}</td>
                </tr>
              </template>
            </tbody>
          </table>
        </div>
      </template>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DashSection from '@/components/DashSection.vue'
import DeltaEraWaiting from '@/components/DeltaEraWaiting.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { MIN_ELIGIBLE, groupByArea } from '@/utils/usage'

const { data, loading, error, span } = useDashData(api.getUsageFirstUse)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
const groups = computed(() => groupByArea(data.value?.features ?? []))
const days = (n: number) => (Number.isInteger(n) ? String(n) : n.toFixed(1))
</script>

<style scoped>
.usage-first-use-area td {
  font-weight: 600;
  color: var(--text-secondary);
  font-size: 12px;
  text-transform: uppercase;
  letter-spacing: 0.04em;
}

.usage-first-use-muted td {
  opacity: 0.5;
}

.usage-first-use-help {
  margin: 0 0 12px;
  font-size: 13px;
  color: var(--text-secondary);
}

.usage-first-use-help summary {
  cursor: pointer;
}

.usage-first-use-help p,
.usage-first-use-help ul {
  margin-top: 6px;
}

.usage-first-use-help ul {
  padding-left: 20px;
}
</style>
