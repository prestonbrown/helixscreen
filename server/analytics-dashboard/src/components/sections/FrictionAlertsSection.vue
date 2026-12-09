<template>
  <DashSection title="System alerts" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`How each alert on the fixed list was closed, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <div class="friction-alerts-legend">
          <span v-for="p in PARTS" :key="p.key"><span class="friction-alerts-swatch" :style="{ background: COLORS[p.key] }"></span>{{ p.label }}</span>
        </div>
        <NoData v-if="data.alerts.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Alert</th>
                <th>Shown</th>
                <th>Acted on</th>
                <th>How it closed</th>
                <th>Devices</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="a in data.alerts" :key="a.alert_id">
                <td>{{ titleCase(a.alert_id) }}</td>
                <td class="mono">{{ Math.round(a.shown).toLocaleString() }}</td>
                <td class="mono">{{ formatRate(a.acted_share) }}</td>
                <td><FrictionStackBar :parts="PARTS.map((p) => ({ ...p, value: a[p.key] }))" :colors="COLORS" /></td>
                <td class="mono">{{ a.devices.toLocaleString() }}</td>
              </tr>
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
import FrictionStackBar from '@/components/FrictionStackBar.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRate, titleCase } from '@/utils/format'

const PARTS = [
  { key: 'acted', label: 'Acted on' },
  { key: 'declined', label: 'Declined' },
  { key: 'dismissed', label: 'Dismissed (backdrop or Esc)' },
  { key: 'other', label: 'Closed by the app, no answer' },
] as const
const COLORS: Record<string, string> = {
  acted: 'var(--accent-green)',
  declined: 'var(--accent-yellow)',
  dismissed: 'var(--accent-red)',
  other: 'var(--text-secondary)',
}

const { data, loading, error, span } = useDashData(api.getFriction)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
</script>

<style scoped>
.friction-alerts-legend {
  display: flex;
  flex-wrap: wrap;
  gap: 16px;
  font-size: 12px;
  color: var(--text-secondary);
  margin-bottom: 10px;
}

.friction-alerts-swatch {
  display: inline-block;
  width: 10px;
  height: 10px;
  border-radius: 2px;
  margin-right: 6px;
}
</style>
