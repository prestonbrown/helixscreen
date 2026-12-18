<template>
  <DashSection title="Compare releases" :loading="false" :error="error">
    <ChartCaption
      text="Each release over its own first days since it went out, so early adopters meet early adopters. The fleet filters do not apply."
    />
    <div class="compare-controls">
      <label class="compare-pick">
        <select v-model="pickA" aria-label="Release">
          <option v-for="v in versions" :key="v" :value="v">{{ v }}</option>
        </select>
      </label>
      <span class="compare-vs">vs</span>
      <label class="compare-pick">
        <select v-model="pickB" aria-label="Baseline">
          <option :value="''">previous stable</option>
          <option v-for="v in versions" :key="v" :value="v">{{ v }}</option>
        </select>
      </label>
      <span class="compare-vs">at</span>
      <DateRangePicker v-model="pickAge" :options="ageOptions" />
    </div>

    <div v-if="loading" class="compare-note">Loading...</div>
    <p v-else-if="!view?.comparison" class="compare-note">{{ view?.reason ?? 'Nothing to compare.' }}</p>
    <template v-else>
      <ReleaseCallsTable :comparison="view.comparison" :source-note="sourceText" />
    </template>
  </DashSection>
</template>

<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { useRoute, useRouter } from 'vue-router'
import DashSection from '@/components/DashSection.vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DateRangePicker from '@/components/DateRangePicker.vue'
import { api } from '@/services/api'
import { useReleasesStore } from '@/stores/releases'
import { compareVersions } from '@/utils/chart'
import { COMPARE_AGES, compareQuery, parseCompareQuery } from '@/utils/releaseCompare'
import ReleaseCallsTable from '@/components/ReleaseCallsTable.vue'
import type { CompareView } from '../../../../telemetry-worker/src/release_sample'

const route = useRoute()
const router = useRouter()
const releases = useReleasesStore()

const ageOptions = COMPARE_AGES.map((d) => ({ label: `${d}d`, value: String(d) }))
const versions = computed(() =>
  (releases.index?.releases ?? []).map((r) => r.version).sort((x, y) => compareVersions(y, x))
)

const initial = parseCompareQuery(route.query as Record<string, string>)
const pickA = ref(initial.a ?? '')
const pickB = ref(initial.b ?? '')
const pickAge = ref(String(initial.age ?? 7))

const view = ref<CompareView | null>(null)
const loading = ref(true)
const error = ref('')

const sourceText = computed(() =>
  view.value?.source === 'snapshot'
    ? `Frozen ${view.value.generated_at?.slice(0, 10)}.`
    : 'Live from the last 90 days.'
)

let latest = 0
async function load() {
  const ticket = ++latest
  loading.value = true
  error.value = ''
  const q = { a: pickA.value || null, b: pickB.value || null, age: Number(pickAge.value) }
  void router.replace({ query: { ...route.query, ...compareQuery(q) } })
  try {
    const result = await api.getReleaseCompare(q)
    if (ticket !== latest) return
    view.value = result
    if (!pickA.value && result.comparison) pickA.value = result.comparison.version
  } catch (e) {
    if (ticket === latest) error.value = e instanceof Error ? e.message : 'Failed to load data'
  } finally {
    if (ticket === latest) loading.value = false
  }
}

watch([pickA, pickB, pickAge], load, { immediate: true })
</script>

<style scoped>
.compare-controls {
  display: flex;
  align-items: center;
  flex-wrap: wrap;
  gap: 10px;
  margin: 12px 0 16px;
}

.compare-pick select {
  padding: 6px 10px;
  background: var(--bg-card);
  border: 1px solid var(--border);
  border-radius: 6px;
  color: var(--text-primary);
  font-size: 13px;
}

.compare-vs {
  color: var(--text-secondary);
  font-size: 13px;
}

.compare-note {
  color: var(--text-secondary);
  font-size: 13px;
  margin-bottom: 12px;
}

</style>
