import type { RouteRecordRaw } from 'vue-router';
const routes: RouteRecordRaw[] = [
  { name: 'Monitoring', path: '/monitor', component: () => import('#/views/monitor/index.vue'), meta: { title: 'page.monitor.title', icon: 'lucide:radio-tower', affixTab: true, order: -1 } },
  { name: 'USBMaintenance', path: '/usb', component: () => import('#/views/monitor/usb.vue'), meta: { title: 'page.monitor.usb', icon: 'lucide:usb' } },
];
export default routes;
