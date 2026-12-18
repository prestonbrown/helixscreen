<template>
  <DashSection title="Where time goes" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`All reported time by what was on screen, ${span}. Panel: a main screen with nothing on top; overlay: a screen on top of it; idle: dimmed, asleep or a screensaver.`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Reported time" :value="formatDuration(data.total_sec)" :subtitle="span" />
          <MetricCard title="Idle" :value="formatRate(data.idle_share, 0)" subtitle="of reported time" />
          <MetricCard title="Top screen" :value="data.screens[0] ? titleCase(data.screens[0].screen) : '-'" :subtitle="data.screens[0] ? formatRate(data.screens[0].share, 0) : ''" />
        </div>
        <NoData v-if="data.screens.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Screen</th>
                <th>Kind</th>
                <th>Share of time</th>
                <th>Devices</th>
                <th>Per device</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="s in shown" :key="`${s.kind}-${s.screen}`">
                <td>{{ titleCase(s.screen) }}</td>
                <td class="usage-time-kind">{{ s.kind }}</td>
                <td>
                  <span class="usage-time-bar" :style="{ width: `${Math.round(s.share * 100)}%` }"></span>
                  <span class="mono">{{ formatRate(s.share) }}</span>
                </td>
                <td class="mono">{{ s.devices.toLocaleString() }}</td>
                <td class="mono">{{ formatDuration(s.per_device_sec) }}</td>
              </tr>
              <tr class="usage-time-rest">
                <td>Idle</td>
                <td></td>
                <td class="mono">{{ formatRate(data.idle_share) }}</td>
                <td></td>
                <td></td>
              </tr>
              <tr class="usage-time-rest">
                <td>Unattributed</td>
                <td></td>
                <td class="mono">{{ formatRate(data.unattributed_share) }}</td>
                <td></td>
                <td></td>
              </tr>
            </tbody>
          </table>
          <button v-if="data.screens.length > TOP" class="usage-time-more" @click="all = !all">
            {{ all ? 'Show the top screens' : `Show all ${data.screens.length} screens` }}
          </button>
        </div>
      </template>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed, ref } from 'vue'
import DashSection from '@/components/DashSection.vue'
import DeltaEraWaiting from '@/components/DeltaEraWaiting.vue'
import ChartCaption from '@/components/ChartCaption.vue'
import MetricCard from '@/components/MetricCard.vue'
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatDuration, formatRate, titleCase } from '@/utils/format'

const TOP = 15
const { data, loading, error, span } = useDashData(api.getUsageTime)
const all = ref(false)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
const shown = computed(() => (all.value ? data.value?.screens ?? [] : (data.value?.screens ?? []).slice(0, TOP)))
</script>

<style scoped>
.usage-time-kind {
  color: var(--text-secondary);
  font-size: 12px;
}

.usage-time-bar {
  display: inline-block;
  height: 8px;
  max-width: 120px;
  margin-right: 8px;
  border-radius: 2px;
  background: var(--accent-blue);
  vertical-align: middle;
}

.usage-time-rest td {
  color: var(--text-secondary);
}

.usage-time-more {
  margin-top: 8px;
  background: none;
  border: none;
  color: var(--accent-blue);
  cursor: pointer;
  font-size: 13px;
}
</style>
