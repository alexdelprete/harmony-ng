import { render, screen } from '@testing-library/svelte';
import userEvent from '@testing-library/user-event';
import { Install } from '../lib/install.svelte';
import { fakeBackend, READY } from '../test/fake-backend';
import RecoveryScreen from './RecoveryScreen.svelte';

describe('RecoveryScreen', () => {
  it('repairs the Hub at the address typed in, and refuses what is no address', async () => {
    const backend = fakeBackend();
    const install = new Install(backend);
    await install.load();
    install.showRecovery();
    render(RecoveryScreen, { install });
    const field = screen.getByLabelText('IP address of the Hub in recovery (optional)');
    const start = screen.getByRole('button', { name: 'Repair this Hub' });

    await userEvent.type(field, '10.0.20.5 bad');
    await userEvent.click(start);
    expect(screen.getByText(/Enter an IP address such as/)).toBeInTheDocument();
    expect(backend.start).not.toHaveBeenCalled();

    await userEvent.clear(field);
    await userEvent.type(field, ' 10.0.20.5 ');
    await userEvent.click(start);
    expect(backend.start).toHaveBeenLastCalledWith(
      READY.script,
      { device: 'recovery', address: '10.0.20.5' },
      expect.any(Function),
    );
  });
});
