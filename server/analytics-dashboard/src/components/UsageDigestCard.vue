<template>
  <div class="digest">
    <p class="digest-lead">
      {{ digest.eligible.toLocaleString() }} devices counting features, idle {{ formatRate(digest.idle_share, 0) }} of reported time,
      last {{ digest.days }} days before the run.
    </p>
    <div class="digest-grid">
      <div>
        <h4>Top screens</h4>
        <p v-for="s in digest.top_screens" :key="s.screen">{{ titleCase(s.screen) }} <span class="mono">{{ formatRate(s.share) }}</span></p>
      </div>
      <div>
        <h4>Most used</h4>
        <p v-for="f in digest.top_features" :key="f.key">{{ f.label }} <span class="mono">{{ formatRate(f.reach) }}</span></p>
      </div>
      <div>
        <h4>Moved</h4>
        <p v-for="m in [...digest.movers.up, ...digest.movers.down]" :key="m.key">
          {{ m.label }}
          <span class="mono" :class="`digest-${ppChange(m.reach, m.prev_reach, true)?.tone ?? 'flat'}`">{{ ppChange(m.reach, m.prev_reach, true)?.text }}</span>
        </p>
        <p v-if="!digest.movers.up.length && !digest.movers.down.length" class="digest-none">Nothing moved.</p>
      </div>
      <div>
        <h4>Funnels: started, then finished</h4>
        <p v-for="f in digest.funnels" :key="f.label">{{ f.label }} <span class="mono">{{ f.starts }} → {{ formatRate(f.completion, 0) }}</span></p>
      </div>
    </div>
  </div>
</template>

<script setup lang="ts">
// A stored weekly report's usage digest, as its email carried it.
import { formatRate, ppChange, titleCase } from '@/utils/format'
import type { UsageDigest } from '../../../telemetry-worker/src/usage'

defineProps<{ digest: UsageDigest }>()
</script>

<style scoped>
.digest-lead {
  color: var(--text-secondary);
  font-size: 13px;
  margin-bottom: 12px;
}

.digest-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(240px, 1fr));
  gap: 16px;
  font-size: 13px;
}

.digest-grid h4 {
  font-size: 12px;
  text-transform: uppercase;
  color: var(--text-secondary);
  margin-bottom: 6px;
}

.digest-grid p {
  display: flex;
  justify-content: space-between;
  gap: 8px;
  margin-bottom: 4px;
}

.digest-good {
  color: var(--accent-green);
}

.digest-bad {
  color: var(--accent-red);
}

.digest-flat,
.digest-none {
  color: var(--text-secondary);
}
</style>
