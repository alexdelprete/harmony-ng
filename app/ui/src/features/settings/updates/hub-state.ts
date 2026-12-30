import { t } from '../../../lib/i18n/index.svelte';
import { HubError } from '../../../lib/services/http';
import type { HubUpdateStatus, InstalledBuild } from '../../../lib/services/types';
import { noWayBackBase } from '../../../lib/services/update';
import { errorMessage } from '../../../lib/util/errors';
import { isRecord } from '../../../lib/util/guards';

/**
 * A refusal of an update call in the user's words: development builds need sign-in, or the Hub
 * could not read its update source (`502`, `source_unread`). On a development channel that keeps
 * the Hub's reason: it names the build that is gone and what to do.
 */
export function hubMessage(error: unknown): string {
  if (error instanceof HubError && isRecord(error.data)) {
    if (error.data.status === 'auth_required') return t('update.error_auth');
    const { status, channel } = error.data;
    if (status === 'source_unread' && (channel === 'stable' || channel === 'beta')) {
      return t('update.source_unread');
    }
  }
  return errorMessage(error);
}

export function buildName(build: Pick<InstalledBuild, 'kind' | 'pr' | 'branch'>): string {
  if (build.kind === 'pr') return t('update.build_pr', { pr: build.pr ?? '' });
  if (build.kind === 'branch') return t('update.build_branch', { branch: build.branch ?? '' });
  return t('update.build_nightly');
}

/** The development build the Hub runs, with its commit; empty for a release. */
export function devBuildLine(status: HubUpdateStatus | null): string {
  const build = status?.build;
  return build?.dev
    ? t('update.dev_installed', { build: buildName(build), commit: build.commit })
    : '';
}

/** The Hub's state when it offers nothing: no way back yet, the last update failed, or current. */
export function hubIdleMessage(status: HubUpdateStatus | null): string {
  const noWayBack = noWayBackBase(status);
  if (noWayBack) return t('update.no_way_back', { base: noWayBack });
  if (status?.update_state === 'failed') {
    return t('update.last_failed', { error: status.update_error ?? '' });
  }
  return t('updates.current');
}
