<template>
  <AppLayout>
    <div class="page">
      <div class="page-header">
        <h2>Friction</h2>
      </div>

      <FrictionTouchSection />
      <FrictionBouncesSection />
      <FrictionWizardSection />
      <FrictionPrintsSection />
      <FrictionAlertsSection />
      <FrictionCameraSection />
    </div>
  </AppLayout>
</template>

<script setup lang="ts">
import AppLayout from '@/components/AppLayout.vue'
import FrictionAlertsSection from '@/components/sections/FrictionAlertsSection.vue'
import FrictionBouncesSection from '@/components/sections/FrictionBouncesSection.vue'
import FrictionCameraSection from '@/components/sections/FrictionCameraSection.vue'
import FrictionPrintsSection from '@/components/sections/FrictionPrintsSection.vue'
import FrictionTouchSection from '@/components/sections/FrictionTouchSection.vue'
import FrictionWizardSection from '@/components/sections/FrictionWizardSection.vue'
</script>
