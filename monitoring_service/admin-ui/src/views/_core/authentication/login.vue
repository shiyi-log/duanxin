<script lang="ts" setup>
import type { VbenFormSchema } from '@vben/common-ui';
import { AuthenticationLogin, z } from '@vben/common-ui';
import { useAuthStore } from '#/store';
const authStore = useAuthStore();
const formSchema: VbenFormSchema[] = [
 { component: 'VbenInputPassword', componentProps: { placeholder: '请输入服务端 ADMIN_TOKEN', autocomplete: 'current-password' }, fieldName: 'password', label: '管理员访问密钥', rules: z.string().min(1, '请输入管理员访问密钥') },
];
</script>
<template>
  <AuthenticationLogin title="登录通知控制台" submit-button-text="登录" sub-title="使用服务端管理员访问密钥管理设备、通知渠道和发送记录。" :form-schema="formSchema" :loading="authStore.loginLoading" :show-code-login="false" :show-qrcode-login="false" :show-register="false" :show-forget-password="false" :show-third-party-login="false" :show-remember-me="false" @submit="authStore.authLogin" />
</template>
