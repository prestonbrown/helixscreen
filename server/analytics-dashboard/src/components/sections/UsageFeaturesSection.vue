<template>
  <DashSection title="Features" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Reach: devices that used a feature, of those on a client that counts it, ${span}. The arrow compares the same length of time before.`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Eligible devices" :value="data.eligible.toLocaleString()" subtitle="on a client that counts features" />
          <MetricCard title="Features used" :value="`${data.features.length} of ${data.features.length + data.unused.length}`" :subtitle="span" />
        </div>
        <NoData v-if="data.features.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Feature</th>
                <th>Reach</th>
                <th>Change</th>
                <th>Devices</th>
                <th>Uses per device</th>
              </tr>
            </thead>
            <tbody>
              <template v-for="g in groups" :key="g.area">
                <tr class="usage-features-area">
                  <td colspan="5">{{ g.area }}</td>
                </tr>
                <tr v-for="f in g.rows" :key="f.key" :class="{ 'usage-features-muted': f.eligible < MIN_ELIGIBLE }">
                  <td>{{ f.label }}</td>
                  <td class="mono">{{ formatRateOf(f.reach, f.devices, f.eligible) }}</td>
                  <td class="mono" :class="`usage-features-${ppChange(f.reach, f.prev_reach, true)?.tone ?? 'flat'}`">
                    {{ ppChange(f.reach, f.prev_reach, true)?.text ?? '-' }}
                  </td>
                  <td class="mono">{{ f.devices.toLocaleString() }}</td>
                  <td class="mono">{{ f.uses_per_device === null ? '-' : f.uses_per_device.toFixed(1) }}</td>
                </tr>
              </template>
            </tbody>
          </table>
        </div>
        <details v-if="data.unused.length" class="usage-features-unused">
          <summary>{{ data.unused.length }} features nobody used {{ span }}</summary>
          <p>{{ data.unused.map((u) => `${u.label} (${u.area})`).join(', ') }}</p>
        </details>

        <div v-if="data.modal_opens.length" class="chart-section">
          <h3>Dialog opens</h3>
          <ChartCaption :text="`Sample-weighted opens of each dialog, and the devices that opened it, ${span}`" />
          <div class="table-wrapper">
            <table class="data-table">
              <thead>
                <tr>
                  <th>Dialog</th>
                  <th>Opens</th>
                  <th>Devices</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="m in data.modal_opens" :key="m.modal">
                  <td>{{ titleCase(m.modal) }}</td>
                  <td class="mono">{{ Math.round(m.opens).toLocaleString() }}</td>
                  <td class="mono">{{ m.devices.toLocaleString() }}</td>
                </tr>
              </tbody>
            </table>
          </div>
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
import MetricCard from '@/components/MetricCard.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRateOf, ppChange, titleCase } from '@/utils/format'
import { MIN_ELIGIBLE, groupByArea } from '@/utils/usage'

const { data, loading, error, span } = useDashData(api.getUsageFeatures)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
const groups = computed(() => groupByArea(data.value?.features ?? []))
</script>

<style scoped>
.usage-features-area td {
  font-weight: 600;
  color: var(--text-secondary);
  font-size: 12px;
  text-transform: uppercase;
  letter-spacing: 0.04em;
}

.usage-features-muted td {
  opacity: 0.5;
}

.usage-features-good {
  color: var(--accent-green);
}

.usage-features-bad {
  color: var(--accent-red);
}

.usage-features-flat {
  color: var(--text-secondary);
}

.usage-features-unused {
  margin: 12px 0 20px;
  font-size: 13px;
  color: var(--text-secondary);
}

.usage-features-unused summary {
  cursor: pointer;
}

.usage-features-unused p {
  margin-top: 6px;
}
</style>
