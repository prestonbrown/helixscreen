<template>
  <DashSection title="Taps that did nothing" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Taps on greyed-out controls, and taps on nothing tappable, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Taps on nothing" :value="formatRate(data.touch_misses.rate)" :subtitle="`${Math.round(data.touch_misses.misses).toLocaleString()} of ${Math.round(data.touch_misses.taps).toLocaleString()} taps`" />
          <MetricCard title="Devices counting taps" :value="data.touch_misses.tap_devices.toLocaleString()" :subtitle="span" />
          <MetricCard title="Greyed-out taps" :value="Math.round(disabledTotal).toLocaleString()" :subtitle="`on ${data.disabled_taps.length} controls`" />
        </div>

        <div class="chart-section">
          <h3>Greyed-out controls tapped</h3>
          <ChartCaption text="Screen and control as the client names them. A renamed control starts a new row from its release." />
          <NoData v-if="data.disabled_taps.length === 0" :era="data" />
          <div v-else class="table-wrapper">
            <table class="data-table">
              <thead>
                <tr>
                  <th>Screen</th>
                  <th>Control</th>
                  <th>Taps</th>
                  <th>Devices</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="t in data.disabled_taps" :key="`${t.screen}:${t.control}`">
                  <td class="mono">{{ t.screen }}</td>
                  <td class="mono">{{ t.control }}</td>
                  <td class="mono">{{ Math.round(t.taps).toLocaleString() }}</td>
                  <td class="mono">{{ t.devices.toLocaleString() }}</td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>

        <div class="friction-touch-grid">
          <div class="chart-section">
            <h3>Taps on nothing, by distance</h3>
            <ChartCaption text="Pixels to the nearest tappable control; none means nothing was near." />
            <div v-for="b in data.touch_misses.by_distance" :key="b.bucket" class="friction-touch-row">
              <span class="mono">{{ b.bucket }}</span>
              <span class="friction-touch-track"><span class="friction-touch-bar" :style="{ width: `${share(b.misses) * 100}%` }"></span></span>
              <span class="mono friction-touch-num">{{ Math.round(b.misses).toLocaleString() }}</span>
            </div>
          </div>
          <div class="chart-section">
            <h3>Taps on nothing, by screen size and UI scale</h3>
            <NoData v-if="data.touch_misses.by_size.length === 0" :era="data" />
            <div v-for="s in data.touch_misses.by_size" v-else :key="`${s.breakpoint}:${s.ui_scale}`" class="friction-touch-row">
              <span class="mono">{{ s.breakpoint }} @ {{ s.ui_scale }}</span>
              <span class="friction-touch-track"><span class="friction-touch-bar" :style="{ width: `${share(s.misses) * 100}%` }"></span></span>
              <span class="mono friction-touch-num">{{ Math.round(s.misses).toLocaleString() }}</span>
            </div>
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
import { formatRate } from '@/utils/format'

const { data, loading, error, span } = useDashData(api.getFriction)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
const disabledTotal = computed(() => (data.value?.disabled_taps ?? []).reduce((n, t) => n + t.taps, 0))
const share = (misses: number) => (data.value && data.value.touch_misses.misses > 0 ? misses / data.value.touch_misses.misses : 0)
</script>

<style scoped>
.friction-touch-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(380px, 1fr));
  gap: 16px;
}

.friction-touch-row {
  display: grid;
  grid-template-columns: 140px 1fr 70px;
  align-items: center;
  gap: 10px;
  font-size: 13px;
  margin-bottom: 6px;
}

.friction-touch-track {
  height: 10px;
  background: var(--bg-main);
  border-radius: 3px;
  overflow: hidden;
}

.friction-touch-bar {
  display: block;
  height: 100%;
  background: var(--accent-yellow);
}

.friction-touch-num {
  text-align: right;
}
</style>
