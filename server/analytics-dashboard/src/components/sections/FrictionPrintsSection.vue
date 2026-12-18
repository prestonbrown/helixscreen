<template>
  <DashSection title="First-layer cancels" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Prints cancelled on their first layer, after a calibration run in the last 7 days and otherwise, ${span}`" />
      <NoData v-if="data.first_layer.prints === 0" :not-applicable="data.not_applicable.prints" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Cancelled on the first layer" :value="formatRate(data.first_layer.rate)" :subtitle="`${Math.round(data.first_layer.first_layer)} of ${Math.round(data.first_layer.prints).toLocaleString()} prints`" color="var(--accent-red)" />
          <MetricCard title="Cancelled at any point" :value="formatRate(data.first_layer.cancels / data.first_layer.prints)" :subtitle="`${Math.round(data.first_layer.cancels)} prints`" />
        </div>
        <ChartCaption text="Counts prints from releases that report calibration ages. A slicer file without layers never counts as a first-layer cancel." />
        <div class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Run in the last 7 days</th>
                <th>Prints after one</th>
                <th>First-layer cancels</th>
                <th>Prints without</th>
                <th>First-layer cancels</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="row in AGE_ROWS" :key="row.key">
                <td>{{ row.label }}</td>
                <td class="mono">{{ Math.round(data.first_layer.by_recent[row.key].recent.prints).toLocaleString() }}</td>
                <td class="mono">{{ formatRate(data.first_layer.by_recent[row.key].recent.rate) }}</td>
                <td class="mono">{{ Math.round(data.first_layer.by_recent[row.key].other.prints).toLocaleString() }}</td>
                <td class="mono">{{ formatRate(data.first_layer.by_recent[row.key].other.rate) }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </template>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import ChartCaption from '@/components/ChartCaption.vue'
import DashSection from '@/components/DashSection.vue'
import MetricCard from '@/components/MetricCard.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRate } from '@/utils/format'

const AGE_ROWS = [
  { key: 'any', label: 'Any of the three' },
  { key: 'coach', label: 'First-Layer Coach' },
  { key: 'pa_tower', label: 'Pressure advance tower' },
  { key: 'calibration', label: 'Guided calibration' },
] as const

const { data, loading, error, span } = useDashData(api.getFriction)
</script>
