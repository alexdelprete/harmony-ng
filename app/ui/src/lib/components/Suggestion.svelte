<script lang="ts">
  import Button from './Button.svelte';

  /** A line that suggests other settings, with the one button that takes them. */
  interface Props {
    text: string;
    action: { label: string; onclick: () => void };
  }

  let { text, action }: Props = $props();

  const textId = $props.id();
</script>

<div class="suggestion">
  <p id={textId}>{text}</p>
  <Button variant="tonal" size="small" aria-describedby={textId} onclick={action.onclick}>
    {action.label}
  </Button>
</div>

<style>
  .suggestion {
    display: flex;
    flex-direction: column;
    align-items: flex-start;
    gap: var(--space-2);
    padding: var(--space-3) var(--space-4) 0;
  }

  p {
    margin: 0;
    font-size: var(--size-subtitle);
    color: var(--text-variant);
  }
</style>
