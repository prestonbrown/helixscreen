<template>
  <AppLayout>
    <div class="page">
      <div class="page-header">
        <h2>Overview</h2>
      </div>

      <OverviewHeadlineSection />
      <HealthReportBody :data="data" :loading="loading" :error="error" />
    </div>
  </AppLayout>
</template>

<script setup lang="ts">
import AppLayout from '@/components/AppLayout.vue'
import HealthReportBody from '@/components/HealthReportBody.vue'
import OverviewHeadlineSection from '@/components/sections/OverviewHeadlineSection.vue'
import { useDashData } from '@/composables/useDashData'
import { api } from '@/services/api'

const { data, loading, error } = useDashData(api.getHealth)
</script>
