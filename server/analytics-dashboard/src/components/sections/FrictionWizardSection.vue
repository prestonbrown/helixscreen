<template>
  <DashSection title="Setup wizard" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Wizard runs sent once telemetry was turned on, ${span}. A run that never finishes is sent after a later one does.`" />
      <NoData v-if="data.wizard.runs === 0" :era="data" :not-applicable="data.not_applicable.wizard" />
      <template v-else>
        <div class="metrics-row">
          <MetricCard title="Runs" :value="Math.round(data.wizard.runs).toLocaleString()" :subtitle="`${Math.round(data.wizard.repeat_runs)} were a second try or later`" />
          <MetricCard title="Finished" :value="formatRate(data.wizard.completion)" :subtitle="`${Math.round(data.wizard.completed)} runs`" color="var(--accent-green)" />
          <MetricCard title="Time to finish" :value="data.wizard.avg_completed_sec === null ? 'n/a' : formatDuration(data.wizard.avg_completed_sec)" subtitle="average of finished runs" />
        </div>
        <div class="chart-section">
          <h3>Runs reaching each step</h3>
          <ChartCaption text="Bar: runs that got this far. Stopped: unfinished runs that ended on the step." />
          <div v-for="s in data.wizard.steps" :key="s.step" class="friction-wizard-row">
            <span>{{ titleCase(s.step) }}</span>
            <span class="friction-wizard-track"><span class="friction-wizard-bar" :style="{ width: `${(s.reached / data.wizard.runs) * 100}%` }"></span></span>
            <span class="mono friction-wizard-num">{{ formatRate(s.reached / data.wizard.runs, 0) }}</span>
            <span class="mono friction-wizard-stop">
              {{ s.abandoned ? `${Math.round(s.abandoned)} stopped` : '' }}
            </span>
          </div>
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
import { formatDuration, formatRate, titleCase } from '@/utils/format'

const { data, loading, error, span } = useDashData(api.getFriction)
</script>

<style scoped>
.friction-wizard-row {
  display: grid;
  grid-template-columns: 160px 1fr 50px 90px;
  align-items: center;
  gap: 10px;
  font-size: 13px;
  margin-bottom: 6px;
}

.friction-wizard-track {
  height: 10px;
  background: var(--bg-main);
  border-radius: 3px;
  overflow: hidden;
}

.friction-wizard-bar {
  display: block;
  height: 100%;
  background: var(--accent-purple);
}

.friction-wizard-num {
  text-align: right;
}

.friction-wizard-stop {
  color: var(--accent-red);
}
</style>
