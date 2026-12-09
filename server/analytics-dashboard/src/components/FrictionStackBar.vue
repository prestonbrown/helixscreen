<template>
  <span class="friction-stack" :title="segs.map((s) => `${s.label} ${formatRate(s.share, 0)}`).join(', ')">
    <span
      v-for="s in segs"
      :key="s.key"
      class="friction-stack-part"
      :style="{ width: `${s.share * 100}%`, background: colors[s.key] ?? 'var(--text-secondary)' }"
    ></span>
  </span>
</template>

<script setup lang="ts">
import { computed } from 'vue'
import { formatRate } from '@/utils/format'
import { segments } from '@/utils/friction'

const props = defineProps<{
  parts: { key: string; label: string; value: number }[]
  /** A design token per part key; a key without one is drawn in --text-secondary. */
  colors: Record<string, string>
}>()

const segs = computed(() => segments(props.parts))
</script>

<style scoped>
.friction-stack {
  display: flex;
  height: 10px;
  min-width: 160px;
  background: var(--bg-main);
  border-radius: 3px;
  overflow: hidden;
}

.friction-stack-part {
  display: block;
  height: 100%;
}
</style>
