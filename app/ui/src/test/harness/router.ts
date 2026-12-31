import {
  createRouter as create,
  type Router,
  type RouterOptions,
} from '../../lib/router/router.svelte';
import {
  routes,
  type RouteLoader,
  type RouteModule,
  type ScreenComponent,
} from '../../lib/router/routes';

export const emptyScreen = (): RouteModule => ({
  default: (() => ({})) as unknown as ScreenComponent,
});

// One per loader, as the router caches them.
const loaders = new Map<RouteLoader, RouteLoader>();
for (const { load } of routes) {
  const screen = emptyScreen();
  if (!loaders.has(load)) loaders.set(load, () => Promise.resolve(screen));
}
const emptyRoutes = routes.map((route) => ({ ...route, load: loaders.get(route.load)! }));

/**
 * The app's router with empty screens. A test that leaves its page is about the way out, and the
 * real screen may take longer to load than a test has on a loaded machine (30 s for the Remote
 * tab). `routes.test.ts` loads the real ones.
 */
export function createRouter(options: RouterOptions = {}): Router {
  return create({ routes: emptyRoutes, ...options });
}
