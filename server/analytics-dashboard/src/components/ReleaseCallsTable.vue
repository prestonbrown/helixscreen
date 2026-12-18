<template>
  <div class="calls">
    <p class="calls-verdict" :class="`calls-verdict-${comparison.verdict.verdict}`">{{ verdictText }}</p>
    <p class="calls-note">
      {{ comparison.version }} against {{ comparison.baseline }}, each over its first
      {{ comparison.age_days }} {{ comparison.age_days === 1 ? 'day' : 'days' }}.
      {{ sourceNote }}
    </p>
    <div class="table-wrapper">
      <table class="data-table">
        <thead>
          <tr>
            <th>Metric</th>
            <th>{{ comparison.version }}</th>
            <th>{{ comparison.baseline }}</th>
            <th>Call</th>
          </tr>
        </thead>
        <tbody>
          <tr>
            <td>devices</td>
            <td class="mono">{{ comparison.a.session_devices.toLocaleString() }}</td>
            <td class="mono">{{ comparison.b.session_devices.toLocaleString() }}</td>
            <td></td>
          </tr>
          <tr v-for="m in comparison.verdict.metrics" :key="m.metric">
            <td>{{ METRIC_NAMES[m.metric] }}</td>
            <td class="mono">{{ metricValue(m.metric, m.a) }}</td>
            <td class="mono">{{ metricValue(m.metric, m.b) }}</td>
            <td>
              <span class="calls-call" :class="`calls-call-${callBadge(m).tone}`">{{ callBadge(m).text }}</span>
              <span v-if="m.p !== undefined && m.call !== 'too_few'" class="calls-p">p {{ formatP(m.p) }}</span>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  </div>
</template>

<script setup lang="ts">
// One release against another: the verdict line and each metric's call. The Releases page's
// compare view and a stored weekly report both show a comparison this way.
import { computed } from 'vue'
import { callBadge, metricValue } from '@/utils/releaseCompare'
import { METRIC_NAMES, verdictLine } from '../../../telemetry-worker/src/release_verdict'
import type { ReleaseComparison } from '../../../telemetry-worker/src/release_sample'

const props = withDefaults(defineProps<{ comparison: ReleaseComparison; sourceNote?: string }>(), { sourceNote: '' })

const verdictText = computed(() => verdictLine(props.comparison.verdict))

function formatP(p: number): string {
  return p < 0.001 ? '< 0.001' : `= ${p.toFixed(3)}`
}
</script>

<style scoped>
.calls-verdict {
  font-size: 18px;
  font-weight: 700;
  margin: 4px 0;
}

.calls-verdict-ok {
  color: var(--accent-green);
}

.calls-verdict-watch {
  color: var(--accent-yellow);
}

.calls-verdict-regressed {
  color: var(--accent-red);
}

.calls-verdict-too_early {
  color: var(--text-secondary);
}

.calls-note {
  color: var(--text-secondary);
  font-size: 13px;
  margin-bottom: 12px;
}

.calls-call {
  font-weight: 600;
}

.calls-call-good {
  color: var(--accent-green);
}

.calls-call-bad {
  color: var(--accent-red);
}

.calls-call-watch {
  color: var(--accent-yellow);
}

.calls-call-neutral {
  color: var(--text-secondary);
}

.calls-p {
  margin-left: 8px;
  color: var(--text-secondary);
  font-size: 12px;
}
</style>
