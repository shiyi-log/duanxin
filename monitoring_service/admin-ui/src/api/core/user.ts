import type { UserInfo } from '@vben/types';
import { monitorApi } from '#/api/monitor';
export async function getUserInfoApi() { return monitorApi<UserInfo>('/admin/me'); }
