<template>
  <DashSection title="Adoption curve" :loading="loading" :error="error">
    <div class="chart-section">
      <div class="adoption-head">
        <h3>Devices per version per day</h3>
        <DateRangePicker v-model="axis" :options="axisOptions" />
      </div>
      <ChartCaption :text="caption" />
      <NoData v-if="dates.length === 0" />
      <LineChart v-else :data="axis === 'since' ? sinceData : chartData" />
    </div>
  </DashSection>
</template>

<script setup lang="ts">
import { computed, ref } from 'vue'
import DashSection from '@/components/DashSection.vue'
import ChartCaption from '@/components/ChartCaption.vue'
import LineChart from '@/components/LineChart.vue'
import NoData from '@/components/NoData.vue'
import DateRangePicker from '@/components/DateRangePicker.vue'
import type { ReleasesData } from '@/services/api'
import { useFiltersStore } from '@/stores/filters'
import { useReleasesStore } from '@/stores/releases'
import { byDaysSinceRelease } from '@/utils/releaseCompare'
import { rangeLabel } from '@/utils/format'
import { seriesColor, todayUtc, trimPartialDays } from '@/utils/series'

const props = defineProps<{
  adoption: ReleasesData['adoption']
  /** Version keys in scorecard order; a version's index picks its color. */
  versions: string[]
  loading: boolean
  error: string
}>()

const filters = useFiltersStore()
const releases = useReleasesStore()
const span = computed(() => rangeLabel(filters.range))

/** Calendar days, or each version's days since its release so their uptake lines up. */
const axis = ref<'calendar' | 'since'>('calendar')
const axisOptions = [
  { label: 'Calendar', value: 'calendar' },
  { label: 'Days since release', value: 'since' }
]
const caption = computed(() =>
  axis.value === 'since'
    ? `Distinct devices on each version by days since its release (day 0 is release day), ${span.value}; untagged builds left out`
    : `Distinct devices with a session on each version per day, ${span.value}; first and current day omitted`
)

const dates = computed(() =>
  trimPartialDays(
    [...new Set(props.adoption.map((r) => r.date))].sort().map((date) => ({ date })),
    todayUtc()
  ).map((d) => d.date)
)

const sinceData = computed(() => {
  const kept = new Set(dates.value)
  const rows = props.adoption.filter((r) => kept.has(r.date))
  const { days, series } = byDaysSinceRelease(rows, releases.index, props.versions, 30)
  return {
    labels: days.map((d) => `day ${d}`),
    datasets: series.map(({ version, devices }) => {
      const color = seriesColor(props.versions.indexOf(version))
      return { label: version, data: devices, borderColor: color, backgroundColor: color, fill: false, tension: 0.3, spanGaps: false }
    })
  }
})

const chartData = computed(() => ({
  labels: dates.value,
  datasets: props.versions.map((version, i) => {
    const byDate = new Map(
      props.adoption.filter((r) => r.version === version).map((r) => [r.date, r.devices])
    )
    return {
      label: version,
      data: dates.value.map((d) => byDate.get(d) ?? 0),
      borderColor: seriesColor(i),
      backgroundColor: seriesColor(i),
      fill: false,
      tension: 0.3
    }
  })
}))
</script>

<style scoped>
.adoption-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
}
</style>
