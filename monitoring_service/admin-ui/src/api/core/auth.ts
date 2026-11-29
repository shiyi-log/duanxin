import { monitorApi } from '#/api/monitor';

export namespace AuthApi {
  /** 登录接口参数 */
  export interface LoginParams {
    password?: string;
    username?: string;
  }

  /** 登录接口返回值 */
  export interface LoginResult {
    accessToken: string;
  }

  export interface RefreshTokenResult {
    data: string;
    status: number;
  }
}

/**
 * 登录
 */
export async function loginApi(data: AuthApi.LoginParams) {
  const result = await monitorApi<{ token: string }>('/admin/login', { method: 'POST', body: JSON.stringify({ password: data.password }) });
  return { accessToken: result.token };
}

/**
 * 刷新accessToken
 */
export async function refreshTokenApi(): Promise<never> {
  throw new Error('Static admin tokens do not refresh');
}

/**
 * 退出登录
 */
export async function logoutApi() { return undefined; }

/**
 * 获取用户权限码
 */
export async function getAccessCodesApi() {
  return ['monitor:admin'];
}
