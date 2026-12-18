<template>
  <div class="friction-digest">
    <p class="friction-digest-lead">
      Taps on nothing {{ formatRate(digest.touch_misses.rate) }} of taps. Setup wizard {{ Math.round(digest.wizard.runs) }} runs,
      {{ formatRate(digest.wizard.completion, 0) }} finished<template v-if="digest.wizard.top_abandoned">, most left at
      {{ titleCase(digest.wizard.top_abandoned.step) }}</template>. Last {{ digest.days }} days before the run.
    </p>
    <div class="friction-digest-grid">
      <div>
        <h4>Greyed-out controls tapped</h4>
        <p v-for="t in digest.disabled_taps" :key="t.key"><span class="mono">{{ t.key }}</span> <span class="mono">{{ Math.round(t.taps) }}</span></p>
        <p v-if="!digest.disabled_taps.length" class="friction-digest-none">None.</p>
      </div>
      <div>
        <h4>Closed at once</h4>
        <p v-for="b in digest.bounces" :key="`${b.kind}:${b.name}`">{{ titleCase(b.name) }} <span class="mono">{{ formatRate(b.rate, 0) }}</span></p>
        <p v-if="!digest.bounces.length" class="friction-digest-none">None opened often enough to rank.</p>
      </div>
      <div>
        <h4>First-layer cancels</h4>
        <p>All prints <span class="mono">{{ formatRate(digest.first_layer.rate) }}</span></p>
        <p>After a calibration run in 7 days <span class="mono">{{ formatRate(digest.first_layer.recent_rate) }}</span></p>
        <p>Otherwise <span class="mono">{{ formatRate(digest.first_layer.other_rate) }}</span></p>
      </div>
      <div>
        <h4>Alerts: acted on</h4>
        <p v-for="a in digest.alerts" :key="a.alert_id">{{ titleCase(a.alert_id) }} <span class="mono">{{ formatRate(a.acted_share, 0) }}</span></p>
        <p v-if="!digest.alerts.length" class="friction-digest-none">None shown.</p>
      </div>
      <div>
        <h4>Camera</h4>
        <p>No picture within 10 s <span class="mono">{{ formatRate(digest.camera.failure_rate) }}</span></p>
        <p v-if="digest.camera.worst">Worst: {{ digest.camera.worst.service }} <span class="mono">{{ formatRate(digest.camera.worst.failure_rate, 0) }}</span></p>
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
// A stored weekly report's friction digest, as its email carried it.
import { formatRate, titleCase } from '@/utils/format'
import type { FrictionDigest } from '../../../telemetry-worker/src/friction'

defineProps<{ digest: FrictionDigest }>()
</script>

<style scoped>
.friction-digest-lead {
  color: var(--text-secondary);
  font-size: 13px;
  margin-bottom: 12px;
}

.friction-digest-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(240px, 1fr));
  gap: 16px;
  font-size: 13px;
}

.friction-digest-grid h4 {
  font-size: 12px;
  text-transform: uppercase;
  color: var(--text-secondary);
  margin-bottom: 6px;
}

.friction-digest-grid p {
  display: flex;
  justify-content: space-between;
  gap: 8px;
  margin-bottom: 4px;
}

.friction-digest-none {
  color: var(--text-secondary);
}
</style>
