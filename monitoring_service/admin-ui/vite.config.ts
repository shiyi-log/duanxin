import { defineConfig } from '@vben/vite-config';

export default defineConfig(async () => {
  return {
    // ant-design-vue 的组件样式是运行时 CSS-in-JS 注入（非静态 css 文件），
    // 共享的 loadApplicationPlugins 已为所有应用注册 viteCssLayerPlugin
    // （包 vxe / tippy 等静态第三方样式），但包不住这些运行时样式；
    // 详见 theme.css 层序注释与 adapter/component 中 InputNumber 的说明。
    application: {
      // Rewriting root imports to per-component paths bypasses vi.mock('vxe-table')
      // in the framework's unit tests. Keep tree-shaking in real builds, but let
      // Vitest exercise the declared module boundary and its explicit fixtures.
      vxeTableLazyImport: !process.env.VITEST,
    },
    vite: {
      resolve: {
        dedupe: ['vue-router'],
      },
      server: {
        host: '127.0.0.1',
        strictPort: true,
        proxy: {
          '/api': {
            changeOrigin: true,

            // The local API port is registered to this project.
            target: process.env.MONITOR_API_TARGET || 'http://127.0.0.1:8767',
            ws: true,
          },
        },
      },
    },
  };
});
