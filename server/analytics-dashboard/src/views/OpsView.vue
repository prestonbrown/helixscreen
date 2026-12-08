<template>
  <AppLayout>
    <div class="page">
      <div class="page-header">
        <h2>Ops</h2>
      </div>

      <DashSection title="Alerts sent" :loading="loading" :error="error">
        <ChartCaption text="Each finding's last alert email, newest first. One finding alerts at most once every 30 days." />
        <p v-if="!data?.alerts.length" class="empty-state">No alert sent yet.</p>
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Date</th>
                <th>Finding</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="a in data.alerts" :key="a.fingerprint">
                <td class="mono">{{ a.date }}</td>
                <td class="mono">{{ a.fingerprint }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </DashSection>

      <DashSection title="Release emails" :loading="loading" :error="error">
        <ChartCaption text="Each release email settled, sent or held back, newest first. 1d is the 24 h email, 3d the 72 h one." />
        <p v-if="!data?.releaseMails.length" class="empty-state">No release email yet.</p>
        <div v-else class="table-wrapper">
          <table class="data-table">
            <thead>
              <tr>
                <th>Date</th>
                <th>Release</th>
                <th>Email</th>
              </tr>
            </thead>
            <tbody>
              <tr v-for="m in data.releaseMails" :key="`${m.version}-${m.email}`">
                <td class="mono">{{ m.date }}</td>
                <td>
                  <router-link :to="{ path: '/releases', query: { compare: m.version, age: m.email } }">{{ m.version }}</router-link>
                </td>
                <td class="mono">{{ m.email }}</td>
              </tr>
            </tbody>
          </table>
        </div>
      </DashSection>
    </div>
  </AppLayout>
</template>

<script setup lang="ts">
import AppLayout from '@/components/AppLayout.vue'
import ChartCaption from '@/components/ChartCaption.vue'
import DashSection from '@/components/DashSection.vue'
import { useLoaded } from '@/composables/useLoaded'
import { api } from '@/services/api'

const { data, loading, error } = useLoaded(() => api.getOps(), () => 'ops')
</script>
