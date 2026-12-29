<script lang="ts">
  import Button from '../../../lib/components/Button.svelte';
  import Chip from '../../../lib/components/Chip.svelte';
  import type { IconPickerHttp } from '../../../lib/components/IconPicker.svelte';
  import SectionLabel from '../../../lib/components/SectionLabel.svelte';
  import Sheet from '../../../lib/components/Sheet.svelte';
  import Stepper from '../../../lib/components/Stepper.svelte';
  import TextField from '../../../lib/components/TextField.svelte';
  import { t } from '../../../lib/i18n/index.svelte';
  import ActivityIconGrid from '../ActivityIconGrid.svelte';
  import ActivityIconPicker from '../ActivityIconPicker.svelte';
  import type { Activity } from '../../../lib/services/types';
  import {
    MAX_ORDER,
    MAX_PAGES,
    pageNames,
    pagePlaces,
    pageTooLong,
    sharedPageName,
    type ActivityDraft,
  } from '../draft';

  /**
   * Name, Display Order, page and icon (docs/UI_INVENTORY.md 6.08): the 28 icons of the legacy
   * editor, and every other one in the full picker.
   */
  interface Props {
    draft: ActivityDraft;
    /** Shows the missing name as an error, once the user tried to go on. */
    showErrors: boolean;
    /** Those on the Hub, for their pages. Absent on a Hub without pages. */
    activities?: readonly Activity[];
    http?: IconPickerHttp;
  }

  let { draft = $bindable(), showErrors, activities, http }: Props = $props();

  let choosingIcon = $state(false);
  const activity = $derived({ name: draft.name, type: draft.rest.type as string | undefined });
  const page = $derived(draft.page.trim());
  const stored = $derived(activities ?? []);
  const pagesInUse = $derived(pageNames(stored));
  const pageHint = $derived.by(() => {
    const { others, shown, pushedOut } = pagePlaces(draft, stored);
    if (others.length === 0) return t('activity_editor.page_hint_first');
    if (page === '') return t('activity_editor.page_hint_none', { page: shown[0] });
    if (!shown.includes(sharedPageName(draft, stored))) {
      return t('activity_editor.page_hint_full', { max: MAX_PAGES, page: shown[0] });
    }
    if (pushedOut !== undefined) {
      return t('activity_editor.page_hint_pushes_out', {
        max: MAX_PAGES,
        page: pushedOut,
        first: shown[0],
      });
    }
    return t('activity_editor.page_hint', { max: MAX_PAGES });
  });
</script>

<div class="name-step">
  <TextField
    label={t('activity_editor.name')}
    bind:value={draft.name}
    autocomplete="off"
    error={showErrors && draft.name.trim() === '' ? t('activity_editor.name_required') : undefined}
  />
  <Stepper
    label={t('activity_editor.order')}
    hint={t('activity_editor.order_hint')}
    bind:value={draft.order}
    min={0}
    max={MAX_ORDER}
  />
  {#if activities}
    <div class="page">
      <TextField
        label={t('activity_editor.page')}
        bind:value={draft.page}
        autocomplete="off"
        onblur={() => (draft.page = sharedPageName(draft, stored))}
        hint={pageHint}
        error={pageTooLong(draft) ? t('activity_editor.page_too_long') : undefined}
      />
      {#if pagesInUse.length > 0}
        <div class="names" role="group" aria-label={t('activity_editor.pages_used')}>
          {#each pagesInUse as name (name)}
            <Chip
              variant="filter"
              label={name}
              bind:selected={() => name === page, () => (draft.page = name)}
            />
          {/each}
        </div>
      {/if}
    </div>
  {/if}
  <SectionLabel id="icon-label" label={t('activity_editor.icon')} level={3} />
  <ActivityIconGrid
    label={t('activity_editor.icon')}
    value={draft.icon}
    {activity}
    onchange={(key) => (draft.icon = key)}
  />
  <div class="more">
    <Button variant="text" onclick={() => (choosingIcon = true)}>
      {t('activity_editor.more_icons')}
    </Button>
  </div>
</div>

<Sheet
  open={choosingIcon}
  title={t('activity_editor.icon')}
  closeLabel={t('actions.close')}
  onclose={() => (choosingIcon = false)}
>
  <ActivityIconPicker
    label={t('activity_editor.icon')}
    value={draft.icon}
    {activity}
    {http}
    onchange={(key) => {
      draft.icon = key;
      choosingIcon = false;
    }}
  />
</Sheet>

<style>
  .name-step {
    display: flex;
    flex-direction: column;
    gap: var(--space-4);
  }

  .page {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
  }

  .names {
    display: flex;
    flex-wrap: wrap;
    gap: var(--space-4) var(--space-2);
  }

  .more {
    display: flex;
  }
</style>
