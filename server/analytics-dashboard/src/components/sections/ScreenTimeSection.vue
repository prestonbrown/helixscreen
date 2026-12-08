<template>
  <DashSection title="Screen Time and Feature Use" :loading="loading" :error="error">
    <template v-if="data">
      <div class="metrics-row">
        <MetricCard
          title="Idle Share"
          :value="idleShare === null ? '-' : formatRate(idleShare, 0)"
          :subtitle="`display dimmed, asleep or on a screensaver, ${span}`"
          color="var(--accent-blue)"
        />
        <MetricCard
          title="Top Screen"
          :value="screens[0]?.name ?? 'N/A'"
          :subtitle="screens[0] ? formatDuration(screens[0].sec) : ''"
          color="var(--accent-green)"
        />
        <MetricCard
          title="Features Used"
          :value="String(actions.length)"
          :subtitle="`of the counted list, ${span}`"
          color="var(--accent-purple)"
        />
      </div>

      <div class="chart-section">
        <h3>Time by Screen</h3>
        <ChartCaption :text="`Awake seconds with each screen on top (panels and overlays), all devices, ${span}`" />
        <DeltaEraWaiting v-if="waiting" :era="data" />
        <NoData v-else-if="screens.length === 0" :era="data" />
        <BarChart v-else :data="screenChartData" :options="horizontalBarOpts" :height="barChartHeight(screens.length)" />
      </div>

      <div class="chart-section">
        <h3>Feature Actions</h3>
        <ChartCaption :text="`Devices that used each counted feature, and total uses, ${span}`" />
        <DeltaEraWaiting v-if="waiting" :era="data" />
        <NoData v-else-if="actions.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr><th>Action</th><th>Devices</th><th>Share of Devices</th><th>Uses</th></tr>
            </thead>
            <tbody>
              <tr v-for="a in actions" :key="a.action">
                <td>{{ titleCase(a.action) }}</td>
                <td class="mono">{{ a.devices }}</td>
                <td class="mono">{{ formatRate(deviceShare(a.devices)) }}</td>
                <td class="mono">{{ a.uses }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </div>

      <div class="chart-section" v-if="waiting || modals.length">
        <h3>Dialog Opens</h3>
        <ChartCaption :text="`Sample-weighted opens of each dialog, all devices, ${span}`" />
        <DeltaEraWaiting v-if="waiting" :era="data" />
        <BarChart v-else :data="modalChartData" :options="horizontalBarOpts" :height="barChartHeight(modals.length)" />
      </div>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import DashSection from '@/components/DashSection.vue'
import BarChart from '@/components/BarChart.vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DeltaEraWaiting from '@/components/DeltaEraWaiting.vue'
import MetricCard from '@/components/MetricCard.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { horizontalBarOpts } from '@/utils/chart'
import { formatDuration, formatRate, titleCase } from '@/utils/format'
import { barChartHeight } from '@/utils/series'

const engagement = useDashData(api.getEngagement)
const data = engagement.data
const span = engagement.span
const loading = engagement.loading
const error = engagement.error

const waiting = computed(
  () => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null),
)

/** Panels and overlays together, most time first: where people actually look. */
const screens = computed(() => {
  const st = data.value?.screen_time
  if (!st) return []
  return [
    ...st.panels.map((p) => ({ name: p.panel, sec: p.awake_sec })),
    ...st.overlays.map((o) => ({ name: o.overlay, sec: o.on_top_sec })),
  ].sort((a, b) => b.sec - a.sec)
})

const idleShare = computed(() => {
  const st = data.value?.screen_time
  return st && st.window_sec > 0 ? st.idle_sec / st.window_sec : null
})

const actions = computed(() => data.value?.feature_actions ?? [])
const modals = computed(() => data.value?.modal_opens ?? [])

const deviceShare = (devices: number) => {
  const total = data.value?.delta_era_devices ?? 0
  return total > 0 ? devices / total : null
}

const screenChartData = computed(() => ({
  labels: screens.value.map((s) => `${s.name} (${formatDuration(s.sec)})`),
  datasets: [{ label: 'Seconds', data: screens.value.map((s) => s.sec), backgroundColor: '#3b82f6' }],
}))

const modalChartData = computed(() => ({
  labels: modals.value.map((m) => m.modal),
  datasets: [{ label: 'Opens', data: modals.value.map((m) => m.opens), backgroundColor: '#f59e0b' }],
}))
</script>
