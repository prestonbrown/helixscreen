<template>
  <DashSection title="Camera streams" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Stream starts by webcam service, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Stream starts" :value="Math.round(data.camera.starts).toLocaleString()" :subtitle="span" />
          <MetricCard title="No picture within 10 s" :value="formatRate(data.camera.failure_rate)" :subtitle="`${Math.round(data.camera.start_failures)} starts`" color="var(--accent-red)" />
        </div>
        <div class="friction-camera-legend">
          <span>Frame rate reached:</span>
          <span v-for="p in FPS_PARTS" :key="p.key"><span class="friction-camera-swatch" :style="{ background: FPS_COLORS[p.key] }"></span>{{ p.label }}</span>
        </div>
        <NoData v-if="data.camera.services.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Service</th>
                <th>Starts</th>
                <th>No picture</th>
                <th>Frame rate</th>
                <th>Still-image time</th>
                <th>Devices</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="s in data.camera.services" :key="s.service">
                <td class="mono">{{ s.service }}</td>
                <td class="mono">{{ Math.round(s.starts).toLocaleString() }}</td>
                <td class="mono">{{ formatRate(s.failure_rate) }}</td>
                <td><FrictionStackBar :parts="FPS_PARTS.map((p) => ({ ...p, value: s.fps[p.key] }))" :colors="FPS_COLORS" /></td>
                <td class="mono">{{ formatDuration(s.fallback_sec) }}</td>
                <td class="mono">{{ s.devices.toLocaleString() }}</td>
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
import MetricCard from '@/components/MetricCard.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatDuration, formatRate } from '@/utils/format'

const FPS_PARTS = [
  { key: 'fps_lt1', label: 'under 1' },
  { key: 'fps_1_5', label: '1 to 5' },
  { key: 'fps_5_10', label: '5 to 10' },
  { key: 'fps_10_20', label: '10 to 20' },
  { key: 'fps_20_plus', label: '20 or more' },
] as const
const FPS_COLORS: Record<string, string> = {
  fps_lt1: 'var(--accent-red)',
  fps_1_5: 'var(--accent-yellow)',
  fps_5_10: 'var(--accent-blue)',
  fps_10_20: 'var(--accent-green)',
  fps_20_plus: 'var(--accent-purple)',
}

const { data, loading, error, span } = useDashData(api.getFriction)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
</script>

<style scoped>
.friction-camera-legend {
  display: flex;
  flex-wrap: wrap;
  gap: 16px;
  font-size: 12px;
  color: var(--text-secondary);
  margin-bottom: 10px;
}

.friction-camera-swatch {
  display: inline-block;
  width: 10px;
  height: 10px;
  border-radius: 2px;
  margin-right: 6px;
}
</style>
