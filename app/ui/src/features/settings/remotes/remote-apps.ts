import type { HubHttpClient } from '../../../lib/services/http';
import { getRemotePlugins } from '../../../lib/services/remote-plugins';

/** An app installed on a remote, as the button map offers it to an activity. */
export interface RemoteApp {
  id: string;
  name: string;
}

/** The apps on the slot's remote; null when the Hub does not say (not an admin, an older Hub). */
export async function readRemoteApps(
  http: Pick<HubHttpClient, 'get' | 'post'>,
  slot: number,
): Promise<RemoteApp[] | null> {
  try {
    const { installed } = await getRemotePlugins(http, slot);
    return installed
      .filter(({ type }) => type === 'app')
      .map(({ id, name }) => ({ id, name: name || id }));
  } catch {
    return null;
  }
}
