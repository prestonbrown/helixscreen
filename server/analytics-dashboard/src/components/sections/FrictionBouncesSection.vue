<template>
  <DashSection title="Closed at once" :loading="loading" :error="error">
    <template v-if="data">
      <ChartCaption :text="`Overlays and dialogs the user closed within 3 seconds of opening, ${span}`" />
      <DeltaEraWaiting v-if="waiting" :era="data" />
      <template v-else>
        <ChartCaption :text="`Counts only releases that report quick closes. Under ${FRICTION_MIN_VOLUME} opens, a rate is greyed and listed last.`" />
        <NoData v-if="rows.length === 0" :era="data" />
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Screen</th>
                <th>Kind</th>
                <th>Opens</th>
                <th>Closed at once</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="r in rows" :key="`${r.kind}:${r.name}`" :class="{ 'friction-bounces-muted': !r.ranked }">
                <td>{{ titleCase(r.name) }}</td>
                <td>{{ r.kind }}</td>
                <td class="mono">{{ Math.round(r.opens).toLocaleString() }}</td>
                <td class="mono">{{ formatRate(r.rate) }}</td>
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
import NoData from '@/components/NoData.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'
import { formatRate, titleCase } from '@/utils/format'
import { bounceRows } from '@/utils/friction'
import { FRICTION_MIN_VOLUME } from '../../../../telemetry-worker/src/friction'

const { data, loading, error, span } = useDashData(api.getFriction)
const waiting = computed(() => !!data.value && (data.value.delta_era_devices === 0 || data.value.filter_not_applicable !== null))
const rows = computed(() => (data.value ? bounceRows(data.value.bounces) : []))
</script>

<style scoped>
.friction-bounces-muted td {
  opacity: 0.5;
}
</style>
