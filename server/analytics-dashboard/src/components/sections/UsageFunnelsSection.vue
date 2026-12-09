<template>
  <DashSection title="Funnels" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Devices reaching each step, and their share of those who started, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <div v-else class="usage-funnels">
        <div v-for="f in data.funnels" :key="f.id" class="usage-funnel">
          <h3>{{ f.label }}</h3>
          <p v-if="!f.steps[0]?.devices" class="usage-funnel-empty">Nobody started one {{ span }}.</p>
          <div v-for="s in f.steps" v-else :key="s.key" class="usage-funnel-step">
            <span class="usage-funnel-label">{{ s.label }}</span>
            <span class="usage-funnel-track">
              <span class="usage-funnel-bar" :style="{ width: `${Math.round((s.of_first ?? 0) * 100)}%` }"></span>
            </span>
            <span class="mono usage-funnel-num">{{ s.devices.toLocaleString() }} ({{ formatRate(s.of_first, 0) }})</span>
          </div>
        </div>
      </div>
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DashSection from '@/components/DashSection.vue'
import DeltaEraWaiting from '@/components/DeltaEraWaiting.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRate } from '@/utils/format'

const { data, loading, error, span } = useDashData(api.getUsageFeatures)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
</script>

<style scoped>
.usage-funnels {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(380px, 1fr));
  gap: 16px;
}

.usage-funnel {
  background: var(--bg-card);
  border: 1px solid var(--border);
  border-radius: 8px;
  padding: 14px 18px;
}

.usage-funnel h3 {
  font-size: 14px;
  margin-bottom: 10px;
}

.usage-funnel-empty {
  color: var(--text-secondary);
  font-size: 13px;
}

.usage-funnel-step {
  display: grid;
  grid-template-columns: 200px 1fr 90px;
  align-items: center;
  gap: 10px;
  font-size: 13px;
  margin-bottom: 6px;
}

.usage-funnel-track {
  height: 10px;
  background: var(--bg-main);
  border-radius: 3px;
  overflow: hidden;
}

.usage-funnel-bar {
  display: block;
  height: 100%;
  background: var(--accent-purple);
}

.usage-funnel-num {
  text-align: right;
}
</style>
