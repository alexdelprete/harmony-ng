import type { SelectOption } from '../../../lib/components/SelectField.svelte';
import { t } from '../../../lib/i18n/index.svelte';
import type { HubHttpClient } from '../../../lib/services/http';
import { getRemotePlugins } from '../../../lib/services/remote-plugins';

/** An app installed on a remote, as the button map offers it to an activity or a key. */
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

/** The remote's apps to pick from, and the stored one when it is not among them. */
export function appOptions(apps: readonly RemoteApp[] | null, stored: string): SelectOption[] {
  return [
    ...(apps ?? []).map(({ id, name }) => ({ value: id, label: name })),
    ...(stored && !apps?.some(({ id }) => id === stored)
      ? [
          {
            value: stored,
            label: apps ? t('remote_map.start_app_missing', { app: stored }) : stored,
          },
        ]
      : []),
  ];
}
