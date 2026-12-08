<template>
  <DashSection title="This week at a glance" :loading="loading" :error="error">
    <div class="metrics-row">
      <MetricCard
        title="New devices"
        :value="fresh === null ? '-' : fresh"
        :subtitle="fresh === null ? 'needs the first-seen register, unfiltered' : `first ever seen, ${span}`"
      />
      <MetricCard title="Crash rate" :value="formatRate(fleet?.crash_rate ?? null)" :subtitle="`crashes per session, ${span}`" />
      <MetricCard title="Print success" :value="formatRate(fleet?.print_success_rate ?? null)" :subtitle="span" />
    </div>

    <div class="overview-card">
      <h3>Newest release</h3>
      <p v-if="!release?.comparison" class="overview-muted">{{ release?.reason ?? 'No comparison yet.' }}</p>
      <template v-else>
        <p class="overview-release">
          <span class="overview-version">{{ release.comparison.version }}</span>
          against {{ release.comparison.baseline }} at day {{ release.comparison.age_days }}:
          <span :class="`overview-verdict-${release.comparison.verdict.verdict}`">{{ VERDICTS[release.comparison.verdict.verdict] }}</span>
          <router-link :to="compareLink" class="overview-link">compare</router-link>
        </p>
        <div class="overview-calls">
          <span v-for="m in release.comparison.verdict.metrics" :key="m.metric" class="overview-call">
            {{ METRIC_NAMES[m.metric] }}
            <span :class="`overview-tone-${callBadge(m).tone}`">{{ callBadge(m).text }}</span>
          </span>
        </div>
      </template>
    </div>

    <div class="overview-card">
      <h3>Needs attention <span class="overview-muted">week {{ report?.week ?? '-' }}</span></h3>
      <p v-if="attention.length === 0" class="overview-muted">Nothing alerted or filed.</p>
      <ul v-else class="overview-attention">
        <li v-for="f in attention" :key="f.fingerprint">
          <span class="overview-action" :class="f.actions.includes('alert') ? 'overview-tone-bad' : 'overview-tone-watch'">
            {{ f.actions.includes('alert') ? 'alert' : 'issue' }}
          </span>
          <router-link :to="f.dashboardPath">{{ f.title }}</router-link>
        </li>
      </ul>
    </div>
  </DashSection>
</template>

<script setup lang="ts">
import { computed, onMounted, ref } from 'vue'
import DashSection from '@/components/DashSection.vue'
import MetricCard from '@/components/MetricCard.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRate } from '@/utils/format'
import { needsAttention, newDevices } from '@/utils/overview'
import { callBadge, compareQuery } from '@/utils/releaseCompare'
import { METRIC_NAMES } from '../../../../telemetry-worker/src/release_verdict'
import type { CompareView } from '../../../../telemetry-worker/src/release_sample'
import type { WeeklyReport } from '../../../../telemetry-worker/src/loop/report'

const VERDICTS = { ok: 'OK', watch: 'WATCH', regressed: 'REGRESSED', too_early: 'TOO EARLY' } as const

const { data: fleet, loading: fleetLoading, error: fleetError, span } = useDashData(api.getOverview)
const release = ref<CompareView | null>(null)
const report = ref<WeeklyReport | null>(null)
const sideLoading = ref(true)
const sideError = ref('')

const loading = computed(() => fleetLoading.value || sideLoading.value)
const error = computed(() => fleetError.value || sideError.value)
const fresh = computed(() => newDevices(fleet.value?.cumulative_devices ?? [], fleet.value?.cumulative_basis))
const attention = computed(() => needsAttention(report.value))
const compareLink = computed(() => {
  const c = release.value?.comparison
  return { path: '/releases', query: c ? compareQuery({ a: c.version, b: c.baseline, age: c.age_days }) : {} }
})

onMounted(async () => {
  try {
    const [view, weeks] = await Promise.all([api.getReleaseCompare({ a: null, b: null, age: null }), api.getReports()])
    release.value = view
    report.value = weeks.length ? await api.getReport(weeks[0]) : null
  } catch (e) {
    sideError.value = e instanceof Error ? e.message : 'Failed to load data'
  } finally {
    sideLoading.value = false
  }
})
</script>

<style scoped>
.overview-card {
  background: var(--bg-card);
  border: 1px solid var(--border);
  border-radius: 8px;
  padding: 16px 20px;
  margin-top: 16px;
}

.overview-card h3 {
  font-size: 14px;
  font-weight: 600;
  margin-bottom: 10px;
}

.overview-muted {
  color: var(--text-secondary);
  font-size: 13px;
  font-weight: 400;
}

.overview-release {
  font-size: 15px;
}

.overview-version {
  font-weight: 700;
  color: var(--accent-blue);
}

.overview-verdict-ok {
  color: var(--accent-green);
  font-weight: 700;
}

.overview-verdict-watch {
  color: var(--accent-yellow);
  font-weight: 700;
}

.overview-verdict-regressed {
  color: var(--accent-red);
  font-weight: 700;
}

.overview-verdict-too_early {
  color: var(--text-secondary);
  font-weight: 700;
}

.overview-link {
  margin-left: 12px;
  font-size: 13px;
}

.overview-calls {
  display: flex;
  flex-wrap: wrap;
  gap: 8px 20px;
  margin-top: 10px;
  font-size: 13px;
  color: var(--text-secondary);
}

.overview-tone-good {
  color: var(--accent-green);
}

.overview-tone-bad {
  color: var(--accent-red);
}

.overview-tone-watch {
  color: var(--accent-yellow);
}

.overview-tone-neutral {
  color: var(--text-primary);
}

.overview-attention {
  list-style: none;
  display: flex;
  flex-direction: column;
  gap: 6px;
  font-size: 14px;
}

.overview-action {
  display: inline-block;
  min-width: 44px;
  font-size: 12px;
  font-weight: 600;
  text-transform: uppercase;
}
</style>
