<script lang="ts" setup>
import { BasicLayout, UserDropdown } from '@vben/layouts';
import { useAuthStore } from '#/store';
const auth = useAuthStore();
</script>
<template><BasicLayout @clear-preferences-and-logout="auth.logout(false)"><template #user-dropdown><UserDropdown avatar="/logo.svg" text="设备管理员" description="自托管监控服务" :menus="[]" @logout="auth.logout(false)" /></template></BasicLayout></template>
