import { describe, expect, it } from 'vitest';
import type { Activity, ActivityStep, Device } from '../../lib/services/types';
import {
  checkDraft,
  draftChanged,
  draftFromActivity,
  duplicateDraft,
  hasNewWarning,
  inputCommands,
  inputCount,
  inputInCondition,
  isInputCommand,
  newDraft,
  nextOrder,
  pageNames,
  pagePlaces,
  sharedPageName,
  powerRole,
  proposedInput,
  proposeInputs,
  replacedPower,
  saveRequest,
  withDeviceInput,
  withoutProposed,
} from './draft';
import { commandStep, delayStep, switchedStep } from './sequence';

const tv: Device = {
  id: '3',
  name: 'TV',
  type: 'Television',
  commands: ['PowerOn', 'PowerOff', 'InputHdmi1', 'InputHdmi2', 'VolumeUp'],
};
const receiver: Device = {
  id: '1',
  name: 'Receiver',
  type: 'AV Receiver',
  isPowerAlwaysOn: true,
  commands: [{ name: 'InputGame' }, { name: 'InputBluetooth' }, { name: 'InputTVAudio' }],
};
const console_: Device = {
  id: '5',
  name: 'Console',
  type: 'Game Console',
  commands: [{ name: 'PowerToggle' }],
};
const streamer: Device = { id: '2', name: 'Streamer', type: 'BT', commands: ['Home', 'Select'] };
const lamp: Device = {
  id: '6',
  name: 'Lamp',
  type: 'MQTT',
  powerOnSequence: [commandStep('6', 'On')],
  commands: [{ name: 'On' }, { name: 'Scene', class: 'input' }],
};
const devices = [tv, receiver, console_, streamer, lamp];

/** A Home Assistant media player: its sources are the options of one command (docs/API.md 12.2). */
const player: Device = {
  id: '8',
  name: 'Player',
  type: 'HomeAssistant',
  commands: [
    { name: 'Play', kind: 'button', ha: { key: 'media_player.play' } },
    {
      name: 'Source',
      kind: 'select',
      class: 'input',
      options: ['Game', 'Radio'],
      ha: { key: 'media_player.source' },
    },
    { name: 'Volume', kind: 'slider', ha: { key: 'media_player.volume' } },
  ],
};
/** A Combined device whose input goes out through that media player (docs/API.md 3.10). */
const combined: Device = {
  id: '9',
  name: 'Stereo',
  type: 'Combined',
  transports: ['ir', 'ha'],
  commands: [
    { name: 'PowerOn', transport: 'ir' },
    {
      name: 'InputSource',
      transport: 'ha',
      ha: { device: '8', key: 'media_player.source' },
    },
  ],
};

/** An If step with nothing wrong but its branches, which are empty. */
const condition = {
  type: 'If',
  when: { deviceId: '3', is: 'on', assumed: true },
  on_unknown: 'else',
  then: [],
  else: [],
};

const stored: Activity = {
  id: '7',
  name: 'Watch TV',
  type: 'WatchTV',
  icon: 'apple_tv.png',
  order: 3,
  isDefault: false,
  favorite: true,
  deviceIds: ['3', '1'],
  startSequence: 'IRCommand|3|InputHdmi1|300\nDelay|1500\nSwitched',
  stopSequence: [{ type: 'Command', deviceId: '3', command: 'PowerOff', commandId: 'c9', x: 1 }],
};

describe('a draft of a stored activity', () => {
  it('saves back every field it came with, the old text steps as the Hub reads them', () => {
    expect(saveRequest(draftFromActivity(stored))).toEqual({
      id: '7',
      name: 'Watch TV',
      type: 'WatchTV',
      icon: 'apple_tv.png',
      order: 3,
      isDefault: false,
      favorite: true,
      deviceIds: ['3', '1'],
      startSequence: [
        { type: 'Command', deviceId: '3', command: 'InputHdmi1', delay: 300 },
        { type: 'Delay', deviceId: '0', command: '', delay: 1500 },
        { type: 'Switched', deviceId: '0', command: 'Switched', delay: 0 },
      ],
      stopSequence: [
        { type: 'Command', deviceId: '3', command: 'PowerOff', commandId: 'c9', x: 1 },
      ],
    });
  });

  it('is unchanged until something is edited; the name is saved trimmed', () => {
    const saved = draftFromActivity(stored);
    const draft = draftFromActivity(stored);

    expect(draftChanged(draft, saved)).toBe(false);
    draft.name = ' Watch TV ';
    expect(draftChanged(draft, saved)).toBe(false);
    draft.deviceIds = ['1', '3'];
    expect(draftChanged(draft, saved)).toBe(true);
  });

  it('keeps a device listed twice once, at its first place', () => {
    expect(draftFromActivity({ ...stored, deviceIds: ['3', '1', '3'] }).deviceIds).toEqual([
      '3',
      '1',
    ]);
  });
});

describe('new activities', () => {
  it('go after the highest order, 99 at most', () => {
    expect(nextOrder([])).toBe(0);
    expect(nextOrder([stored, { ...stored, order: 10 }])).toBe(11);
    expect(nextOrder([{ ...stored, order: 99 }])).toBe(99);
  });

  it('start empty, as Custom activities with no id', () => {
    const draft = newDraft([stored]);

    expect(saveRequest(draft)).toEqual({
      type: 'Custom',
      name: '',
      icon: 'watchtv.png',
      order: 4,
      deviceIds: [],
      startSequence: [],
      stopSequence: [],
    });
  });

  it('copy the devices and steps of another, under a new name, with no id', () => {
    const request = saveRequest(duplicateDraft(stored, [stored], 'Watch TV (copy)'));

    expect(request.id).toBeUndefined();
    expect(request).toMatchObject({ name: 'Watch TV (copy)', order: 4, deviceIds: ['3', '1'] });
    expect(request.startSequence).toHaveLength(3);
  });
});

describe('inputs', () => {
  it('are the commands named Input<Name>, or classed as input', () => {
    expect(inputCommands(tv)).toEqual(['InputHdmi1', 'InputHdmi2']);
    expect(inputCommands(lamp)).toEqual(['Scene']);
    expect(isInputCommand({ name: 'InputHdmi1', class: 'action' })).toBe(false);
    expect(isInputCommand('Input')).toBe(false);
  });

  it('include commands listed in device.inputs even without the Input prefix (#1239)', () => {
    const webos = {
      id: '9',
      name: 'LG TV',
      type: 'plugin:lg-webos',
      commands: ['PowerOn', 'HDMI 1', 'HDMI 2', 'Netflix', 'InputHdmi3'],
      inputs: [
        { name: 'HDMI 1', command: 'HDMI 1' },
        { name: 'HDMI 2', command: 'HDMI 2' },
        { name: 'HDMI 3', command: 'InputHdmi3' },
        { name: 'Duplicate', command: 'hdmi 1' },
        { name: 'TV' },
      ],
    };
    expect(inputCommands(webos)).toEqual(['InputHdmi3', 'HDMI 1', 'HDMI 2']);
  });

  it('change in place, keeping the delay and hold of the step', () => {
    const steps = [commandStep('2', 'Home'), { ...commandStep('3', 'InputHdmi1'), delay: 400 }];

    expect(withDeviceInput(steps, tv, 'InputHdmi2')).toEqual([
      commandStep('2', 'Home'),
      { ...commandStep('3', 'InputHdmi2'), delay: 400 },
    ]);
    expect(withDeviceInput(steps, tv, null)).toEqual([commandStep('2', 'Home')]);
  });

  it('go before the Switched point when added', () => {
    const steps = [commandStep('2', 'Home'), switchedStep(), delayStep()];

    expect(withDeviceInput(steps, tv, 'InputHdmi1')).toEqual([
      commandStep('2', 'Home'),
      commandStep('3', 'InputHdmi1'),
      switchedStep(),
      delayStep(),
    ]);
    expect(withDeviceInput([], tv, 'InputHdmi1')).toEqual([commandStep('3', 'InputHdmi1')]);
  });

  it('are proposed when a device has one, or one named after another device', () => {
    expect(proposedInput(lamp, [], devices)).toBe('Scene');
    expect(proposedInput(receiver, [console_], devices)).toBe('InputGame');
    expect(proposedInput(receiver, [streamer], devices)).toBe('InputBluetooth');
    expect(proposedInput(receiver, [tv], devices)).toBe('InputTVAudio');
    expect(proposedInput(tv, [receiver, console_], devices)).toBeNull();
  });

  it('are not proposed when the command needs a value, which the user has to choose', () => {
    expect(inputCommands(player)).toEqual(['Source']);
    expect(proposedInput(player, [console_], devices)).toBeNull();
    const draft = { ...newDraft([]), deviceIds: ['8', '9', '6'] };
    // The Combined device's command is judged by the Home Assistant device it points at, which
    // need not be in the activity.
    for (const deviceIds of [draft.deviceIds, ['9', '6']]) {
      const { startSequence, proposed } = proposeInputs({ ...draft, deviceIds }, [
        ...devices,
        player,
        combined,
      ]);
      expect([...proposed]).toEqual([['6', 'Scene']]);
      expect(startSequence).toEqual([commandStep('6', 'Scene')]);
    }
  });

  it('are not guessed from what is left beside a command that needs a value', () => {
    const commands = [...player.commands, { name: 'InputGame' }, { name: 'InputRadio' }];

    // InputRadio alone would not be the only input: the source list is there too.
    expect(
      proposedInput({ ...player, commands: [...commands.slice(0, 3), commands[4]] }, [], devices),
    ).toBe(null);
    expect(proposedInput({ ...player, commands }, [console_], devices)).toBe('InputGame');
  });

  it('are not proposed by name either when the command needs a value', () => {
    const named = {
      ...combined,
      commands: [
        { name: 'InputTv', transport: 'ir' },
        { name: 'InputGame', transport: 'ha', ha: { device: '8', key: 'media_player.source' } },
      ],
    };

    expect(proposedInput(named, [console_], [...devices, player])).toBeNull();
    expect(proposedInput(named, [tv], [...devices, player])).toBe('InputTv');
  });

  it('proposes inputs without the Input prefix using exact or entry names (#1239)', () => {
    const soundbar: Device = {
      id: '20',
      name: 'Soundbar',
      type: 'Audio',
      commands: ['TV', 'Apple TV', 'Bluetooth', 'Xbox', 'HDMI 1'],
      inputs: [
        { name: 'TV', command: 'TV' },
        { name: 'Apple TV', command: 'Apple TV' },
        { name: 'PlayStation', command: 'HDMI 1' },
        { name: 'Xbox', command: 'Xbox' },
      ],
    };
    const xbox: Device = { id: '21', name: 'Xbox', type: 'Game', commands: ['PowerOn'] };
    const ps5: Device = { id: '22', name: 'PlayStation', type: 'Game', commands: ['PowerOn'] };
    expect(proposedInput(soundbar, [tv], [soundbar, tv])).toBe('TV');
    expect(proposedInput(soundbar, [xbox], [soundbar, xbox])).toBe('Xbox');
    expect(proposedInput(soundbar, [ps5], [soundbar, ps5])).toBe('HDMI 1');
  });

  it('are proposed only for the devices that have none yet', () => {
    const draft = { ...newDraft([]), deviceIds: ['3', '1', '5', '6'] };
    draft.startSequence = [commandStep('6', 'Scene')];

    const { startSequence, proposed } = proposeInputs(draft, devices);

    expect([...proposed]).toEqual([['1', 'InputGame']]);
    expect(startSequence).toEqual([commandStep('6', 'Scene'), commandStep('1', 'InputGame')]);
  });

  it('are not proposed beside one under a condition, which that would defeat', () => {
    const condition: ActivityStep = {
      type: 'If',
      when: { deviceId: '1', is: 'on', at: 'start' },
      on_unknown: 'else',
      then: [],
      else: [commandStep('1', 'InputGame')],
    };
    const draft = { ...newDraft([]), deviceIds: ['1', '5', '6'], startSequence: [condition] };
    expect(inputInCondition(draft, receiver)).toBe(true);
    expect(inputInCondition(draft, lamp)).toBe(false);
    expect(inputCount(draft, devices)).toEqual({ set: 1, total: 2 });

    const { startSequence, proposed } = proposeInputs(draft, devices);
    expect([...proposed]).toEqual([['6', 'Scene']]);
    expect(startSequence).toEqual([condition, commandStep('6', 'Scene')]);
    // One that is sent whatever the condition says is the activity's input.
    const both = { ...draft, startSequence: [condition, commandStep('1', 'InputBluetooth')] };
    expect(inputInCondition(both, receiver)).toBe(false);
  });

  it('are taken back without the steps added since, nor an input changed since', () => {
    const added = [commandStep('5', 'PowerToggle'), delayStep()];
    const draft = { ...newDraft([]), deviceIds: ['3', '1', '5'] };
    draft.startSequence = [commandStep('1', 'InputGame'), ...added, commandStep('3', 'InputHdmi2')];
    const proposed = new Map([
      ['1', 'InputGame'],
      ['3', 'InputHdmi1'],
    ]);

    expect(withoutProposed(draft, proposed, devices)).toEqual([
      ...added,
      commandStep('3', 'InputHdmi2'),
    ]);
  });
});

describe('a device the Hub lists without a type', () => {
  it('still names the input it is plugged into', () => {
    const box = { id: '9', name: 'Game box', commands: ['Home'] } as unknown as Device;

    expect(proposedInput(receiver, [box], devices)).toBe('InputGame');
  });
});

describe('powerRole', () => {
  it('says how the Hub powers the device', () => {
    expect(powerRole(receiver)).toBe('always_on');
    expect(powerRole(lamp)).toBe('sequence');
    expect(powerRole(tv)).toBe('discrete');
    expect(powerRole(console_)).toBe('toggle');
    expect(powerRole(streamer)).toBe('none');
  });
});

describe('replacedPower', () => {
  const ha: Device = {
    id: '8',
    name: 'Fan',
    type: 'HomeAssistant',
    commands: [
      { name: 'Start', class: 'power_on' },
      { name: 'Switch', class: 'power_toggle' },
      { name: 'Power', class: 'action' },
      { name: 'PowerOff' },
    ],
  };
  const replaced = (
    sequence: 'start' | 'stop',
    steps: ActivityStep[],
    { deviceIds = ['3', '1', '5', '8'], id = '7' } = {},
  ) => {
    const draft = draftFromActivity({
      ...stored,
      id,
      deviceIds,
      startSequence: [],
      stopSequence: [],
      [`${sequence}Sequence`]: steps,
    });
    return replacedPower(draft, sequence, [...devices, ha]).map(({ name }) => name);
  };

  it('counts the command of that sequence, letter case aside', () => {
    expect(replaced('start', [commandStep('3', 'poweron')])).toEqual(['TV']);
    expect(replaced('stop', [commandStep('3', 'PowerOff')])).toEqual(['TV']);
    expect(replaced('start', [commandStep('3', 'PowerOff')])).toEqual([]);
    expect(replaced('stop', [commandStep('3', 'PowerOn')])).toEqual([]);
    expect(replaced('start', [commandStep('3', 'InputHdmi1'), delayStep()])).toEqual([]);
  });

  it.each(['PowerToggle', 'Power'])('counts %s both ways', (command) => {
    expect(replaced('start', [commandStep('5', command)])).toEqual(['Console']);
    expect(replaced('stop', [commandStep('5', command)])).toEqual(['Console']);
  });

  it('leaves out a device that is always on, which the Hub never switches', () => {
    expect(replaced('start', [commandStep('1', 'PowerOn')])).toEqual([]);
    expect(replaced('stop', [commandStep('1', 'PowerOff')])).toEqual([]);
  });

  it('leaves out a device outside the activity, unless the turn-on steps name it', () => {
    // The Hub adds the devices of the turn-on steps to the activity's own (config_store.c).
    expect(replaced('stop', [commandStep('3', 'PowerOff')], { deviceIds: ['5'] })).toEqual([]);
    expect(replaced('start', [commandStep('3', 'PowerOn')], { deviceIds: ['5'] })).toEqual(['TV']);
  });

  it('goes by the class of a Home Assistant command, its name only without one', () => {
    expect(replaced('start', [commandStep('8', 'Start')])).toEqual(['Fan']);
    expect(replaced('stop', [commandStep('8', 'Start')])).toEqual([]);
    expect(replaced('stop', [commandStep('8', 'Switch')])).toEqual(['Fan']);
    expect(replaced('start', [commandStep('8', 'Power')])).toEqual([]);
    expect(replaced('stop', [commandStep('8', 'PowerOff')])).toEqual(['Fan']);
    expect(replaced('start', [commandStep('8', 'PowerOn')])).toEqual([]);
  });

  it('finds none for Power Off, which has no devices of its own', () => {
    expect(replaced('start', [commandStep('3', 'PowerOff')], { id: '-1' })).toEqual([]);
    expect(replaced('stop', [commandStep('3', 'PowerOn')], { id: '-1' })).toEqual([]);
  });
});

describe('the page of an activity', () => {
  const on = (id: string, order: number, page?: unknown): Activity => ({
    id,
    name: id,
    order,
    deviceIds: [],
    startSequence: [],
    stopSequence: [],
    ...(page !== undefined && { page }),
  });

  it('lists the pages once, in the order of the activities', () => {
    const activities = [on('1', 5, 'Music'), on('2', 1, 'TV'), on('3', 2), on('4', 3, 'TV')];

    expect(pageNames([...activities, on('5', 4, ''), on('6', 0, 7)])).toEqual(['TV', 'Music']);
  });

  it('works out the pages of the remote as the Hub does, with the draft in its place', () => {
    const others = [
      on('1', 1, 'TV'),
      on('3', 3, 'Theater'),
      on('4', 4, 'Music'),
      on('5', 5, 'Kids'),
    ];
    const places = (order: number, page: string, id?: string) =>
      pagePlaces({ ...newDraft([]), id, order, page }, [...others, on('2', 9)]);

    expect(places(0, 'Games', '2')).toMatchObject({
      shown: ['Games', 'TV', 'Theater', 'Music'],
      pushedOut: 'Kids',
    });
    expect(places(6, 'Games', '2')).toMatchObject({
      others: ['TV', 'Theater', 'Music', 'Kids'],
      shown: ['TV', 'Theater', 'Music', 'Kids'],
      pushedOut: undefined,
    });
    // a page that did not fit before is not pushed out by this activity
    const five = [...others, on('6', 6, 'Games'), on('2', 9)];
    expect(pagePlaces({ ...newDraft([]), id: '2', order: 9, page: 'TV' }, five).pushedOut).toBe(
      undefined,
    );
    // of the same Display Order: in its own place, and a new one after the others
    const tied = [on('1', 1, 'TV'), on('2', 1), on('3', 1, 'Theater')];
    const draft = { ...newDraft([]), order: 1, page: 'Games' };
    expect(pagePlaces({ ...draft, id: '2' }, tied).shown).toEqual(['TV', 'Games', 'Theater']);
    expect(pagePlaces(draft, tied).shown).toEqual(['TV', 'Theater', 'Games']);
  });

  it('is spelled as on the other activities, which leaves its only one free to change it', () => {
    const stored = [on('1', 1, 'TV'), on('2', 2, 'Kids'), on('3', 3, 'Café')];
    const spelled = (page: string) => sharedPageName({ ...newDraft([]), id: '2', page }, stored);

    expect(['tv ', 'CAFÉ', 'cafe', 'KIDS', ''].map(spelled)).toEqual([
      'TV',
      'Café',
      'cafe',
      'KIDS',
      '',
    ]);

    const both = [...stored, on('4', 4, 'tv')];
    expect(sharedPageName({ ...newDraft([]), id: '2', page: 'tv' }, both)).toBe('tv');
  });

  it('sends it trimmed, and none for an activity that never had one', () => {
    const plain = draftFromActivity(on('1', 1));

    expect(saveRequest(plain)).not.toHaveProperty('page');
    expect(saveRequest({ ...plain, page: ' ' })).not.toHaveProperty('page');
    expect(saveRequest({ ...plain, page: ' Kids ' }).page).toBe('Kids');
  });

  it('keeps a stored one, and sends an empty one to take the activity off it', () => {
    const paged = draftFromActivity(on('1', 1, 'TV'));

    expect(saveRequest(paged).page).toBe('TV');
    expect(saveRequest({ ...paged, page: '' }).page).toBe('');
    expect(draftChanged({ ...paged, page: '' }, paged)).toBe(true);
  });

  it('is the one of the activity it was copied from', () => {
    const source = on('1', 1, 'TV');

    expect(saveRequest(duplicateDraft(source, [source], 'Copy')).page).toBe('TV');
  });

  it('is refused from 20 bytes on, which can be fewer letters', () => {
    const named = (page: string) => checkDraft({ ...newDraft([]), name: 'TV', page }, devices);

    expect(named('x'.repeat(19))).toEqual([]);
    expect(named('x'.repeat(20))).toEqual([{ level: 'error', code: 'page_too_long' }]);
    expect(named('é'.repeat(10))).toEqual([{ level: 'error', code: 'page_too_long' }]);
  });
});

describe('checkDraft', () => {
  it('finds nothing in a consistent activity', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    draft.startSequence = [commandStep('3', 'inputhdmi1'), delayStep(), switchedStep()];
    draft.stopSequence = [commandStep('2', 'HID:KEY_HOME')];

    expect(checkDraft(draft, devices)).toEqual([]);
  });

  it('lists errors first, then warnings, with where they are', () => {
    const draft = { ...newDraft([]), name: ' ', deviceIds: ['3', '42'] };
    draft.startSequence = [
      commandStep('3', 'InputHdmi1'),
      commandStep('3', 'Mute'),
      commandStep('9', 'PowerOn'),
      commandStep('3', ''),
      commandStep('3', 'InputHdmi2'),
      commandStep('5', 'PowerToggle'),
      switchedStep(),
      switchedStep(),
    ];

    expect(checkDraft(draft, devices)).toEqual([
      { level: 'error', code: 'name_missing' },
      {
        level: 'error',
        code: 'step_device_missing',
        sequence: 'start',
        step: 3,
        command: 'PowerOn',
      },
      { level: 'error', code: 'step_command_missing', sequence: 'start', step: 4 },
      { level: 'warning', code: 'device_missing', device: '42' },
      {
        level: 'warning',
        code: 'step_command_unknown',
        sequence: 'start',
        step: 2,
        device: 'TV',
        command: 'Mute',
      },
      {
        level: 'warning',
        code: 'input_twice',
        sequence: 'start',
        step: 5,
        device: 'TV',
        command: 'InputHdmi2',
      },
      {
        level: 'warning',
        code: 'step_device_outside',
        sequence: 'start',
        step: 6,
        device: 'Console',
      },
      { level: 'warning', code: 'switched_twice', sequence: 'start', step: 8 },
    ]);
  });

  it('warns of a step without the value its command needs, in a branch too', () => {
    const draft = { ...newDraft([]), name: 'Radio', deviceIds: ['8', '9'] };
    const missing = (sequence: string, step: number, device: string, command: string) => ({
      level: 'warning',
      code: 'step_value_missing',
      sequence,
      step,
      device,
      command,
    });
    draft.startSequence = [
      commandStep('8', 'Play'),
      commandStep('8', 'source'),
      { ...condition, then: [commandStep('8', 'Volume')] },
      commandStep('9', 'InputSource'),
    ];
    draft.stopSequence = [
      { ...commandStep('8', 'Volume'), value: null },
      { ...commandStep('8', 'Source'), value: '' },
    ];
    const all = [...devices, player, combined];

    expect(checkDraft(draft, all)).toEqual([
      missing('start', 2, 'Player', 'source'),
      missing('start', 3, 'Player', 'Volume'),
      missing('start', 4, 'Stereo', 'InputSource'),
      missing('stop', 1, 'Player', 'Volume'),
      missing('stop', 2, 'Player', 'Source'),
    ]);

    // 0 is a value: a slider at its low end.
    draft.startSequence = [
      { ...commandStep('8', 'Source'), value: 'Radio' },
      { ...condition, then: [{ ...commandStep('8', 'Volume'), value: 0 }] },
      { ...commandStep('9', 'InputSource'), value: 'Game' },
    ];
    draft.stopSequence = [{ ...commandStep('8', 'Volume'), value: 0 }];
    expect(checkDraft(draft, all)).toEqual([]);
  });

  it('looks at the command a step picks by its id or transport, among two of one name', () => {
    const twice = {
      ...combined,
      commands: [
        { id: 'c1', name: 'InputTv', transport: 'ir' },
        {
          id: 'c2',
          name: 'InputTv',
          transport: 'ha',
          ha: { device: '8', key: 'media_player.source' },
        },
      ],
    };
    const codes = (picked: Partial<ActivityStep>) => {
      const draft = { ...newDraft([]), name: 'TV', deviceIds: ['9'] };
      draft.startSequence = [{ ...commandStep('9', 'InputTv'), ...picked }];
      return checkDraft(draft, [player, twice]).map(({ code }) => code);
    };

    expect(codes({})).toEqual([]);
    expect(codes({ commandId: 'c1' })).toEqual([]);
    expect(codes({ commandId: 'c2' })).toEqual(['step_value_missing']);
    expect(codes({ transport: 'ha' })).toEqual(['step_value_missing']);
  });

  it('checks the steps in the branches of an If step, at the step', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    const nested = { ...condition, then: [commandStep('9', 'Play')] };
    draft.startSequence = [
      delayStep(),
      { ...condition, then: [commandStep('3', 'InputHdmi1')], else: [nested, delayStep()] },
      { ...condition, then: [commandStep('6', 'Scene')] },
    ];

    expect(checkDraft(draft, devices)).toEqual([
      {
        level: 'error',
        code: 'step_device_missing',
        sequence: 'start',
        step: 2,
        command: 'Play',
      },
      {
        level: 'warning',
        code: 'step_device_outside',
        sequence: 'start',
        step: 3,
        device: 'Lamp',
      },
    ]);
  });

  it('finds a wait that nothing ends, on a Hub that runs the rules', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    draft.stopSequence = [delayStep(), { ...commandStep('3', 'InputHdmi1'), complete: 'acked' }];

    expect(checkDraft(draft, devices)).toEqual([]);
    expect(checkDraft(draft, devices, true)).toEqual([
      {
        level: 'warning',
        code: 'step_unconfirmed',
        sequence: 'stop',
        step: 2,
        command: 'InputHdmi1',
      },
    ]);
  });

  it('finds such a wait in a branch of an If step, at the step', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    const wait = { ...commandStep('3', 'InputHdmi1'), complete: 'acked' };
    draft.startSequence = [{ ...condition, else: [wait] }];

    expect(checkDraft(draft, devices)).toEqual([]);
    expect(checkDraft(draft, devices, true)).toEqual([
      {
        level: 'warning',
        code: 'step_unconfirmed',
        sequence: 'start',
        step: 1,
        command: 'InputHdmi1',
      },
    ]);
  });

  it('finds what the Hub refuses in a condition, each problem once', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3', '5'] };
    const gone = { deviceId: '99', is: 'on' };
    const noInput = { deviceId: '3', is: 'input', value: 'HDMI 9' };
    draft.startSequence = [
      delayStep(),
      { type: 'If', when: { all: [gone, { not: gone }, noInput] }, then: [], else: [] },
      {
        ...condition,
        then: [commandStep('3', ''), commandStep('5', 'PowerToggle')],
        else: [{ ...condition, else: [commandStep('5', '')] }],
      },
    ];

    const at = { level: 'error', sequence: 'start' };
    expect(checkDraft(draft, devices)).toEqual([
      { ...at, code: 'condition_device_missing', step: 2 },
      { ...at, code: 'condition_state_missing', step: 2, device: 'TV' },
      { ...at, code: 'condition_unknown_missing', step: 2 },
      { ...at, code: 'condition_empty', step: 2 },
      { ...at, code: 'step_command_missing', step: 3 },
      { ...at, code: 'condition_power', step: 3, device: 'Console', command: 'PowerToggle' },
    ]);
    // Without the devices, only what the step itself says.
    expect(checkDraft(draft, null).map(({ code }) => code)).toEqual([
      'condition_unknown_missing',
      'condition_empty',
      'step_command_missing',
    ]);
  });

  it('warns of a condition on a state that the Hub never knows', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    const when = { deviceId: '3', is: 'on' };
    const step = { ...condition, when, then: [delayStep()] };
    draft.stopSequence = [step];
    const seen = devices.map((device) => ({ ...device, stateSource: 'probe' as const }));

    expect(checkDraft(draft, seen)).toEqual([]);
    expect(checkDraft(draft, devices)).toEqual([
      { level: 'warning', code: 'condition_never_known', sequence: 'stop', step: 1, device: 'TV' },
    ]);
    draft.stopSequence = [{ ...step, when: { ...when, assumed: true } }];
    expect(checkDraft(draft, devices)).toEqual([]);
  });

  it('finds a wait for a state that its device cannot show', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    draft.startSequence = [
      { ...commandStep('3', 'InputHdmi1'), complete: 'verified', verify: { condition: 'on' } },
    ];
    const seen = devices.map((device) => ({ ...device, stateSource: 'probe' as const }));

    expect(checkDraft(draft, devices)).toEqual([]);
    expect(checkDraft(draft, seen, true)).toEqual([]);
    expect(checkDraft(draft, devices, true)).toEqual([
      { level: 'warning', code: 'step_unverified', sequence: 'start', step: 1, device: 'TV' },
    ]);
  });

  it('finds such a state in a branch of an If step, at the step', () => {
    const draft = { ...newDraft([]), name: 'TV', deviceIds: ['3'] };
    const verified = {
      ...commandStep('3', 'InputHdmi1'),
      complete: 'verified',
      verify: { condition: 'on' },
    };
    draft.startSequence = [{ ...condition, then: [verified] }];
    const seen = devices.map((device) => ({ ...device, stateSource: 'probe' as const }));

    expect(checkDraft(draft, seen, true)).toEqual([]);
    expect(checkDraft(draft, devices, true)).toEqual([
      { level: 'warning', code: 'step_unverified', sequence: 'start', step: 1, device: 'TV' },
    ]);
  });

  it('lets the Power Off steps name any device', () => {
    const powerOff = { ...newDraft([]), id: '-1', name: 'PowerOff' };
    powerOff.startSequence = [commandStep('3', 'PowerOff')];

    expect(checkDraft(powerOff, devices)).toEqual([]);
  });
});

describe('hasNewWarning', () => {
  const saved = { ...newDraft([]), id: '2', name: 'TV', deviceIds: ['3'] };
  saved.startSequence = [delayStep(), commandStep('3', 'Mute')];

  it('leaves out the warnings the activity was stored with, moved steps included', () => {
    expect(hasNewWarning(saved, saved, devices)).toBe(false);
    const moved = { ...saved, startSequence: [...saved.startSequence].reverse() };
    expect(hasNewWarning(moved, saved, devices)).toBe(false);
  });

  it('tells the same command of two devices apart', () => {
    const other = { ...player, id: '10', name: 'Kitchen' };
    const all = [...devices, player, other];
    const saved = { ...newDraft([]), name: 'Radio', deviceIds: ['8', '10'] };
    saved.startSequence = [commandStep('8', 'Source')];
    const steps = [commandStep('8', 'Source'), commandStep('10', 'Source')];

    expect(hasNewWarning({ ...saved, startSequence: steps }, saved, all)).toBe(true);
    // In one If step, each is said.
    const branch = { ...saved, startSequence: [{ ...condition, then: steps }] };
    expect(checkDraft(branch, all).map(({ device }) => device)).toEqual(['Player', 'Kitchen']);
  });

  it('finds the one a change brought, and leaves errors to checkDraft', () => {
    expect(hasNewWarning({ ...saved, deviceIds: [] }, saved, devices)).toBe(true);
    expect(hasNewWarning({ ...saved, name: '' }, saved, devices)).toBe(false);
  });
});

describe('mediaDevice', () => {
  it('omits mediaDevice when unset and round-trips explicit, none, and clear values', () => {
    const plain = draftFromActivity({
      id: '1',
      name: 'TV',
      order: 0,
      deviceIds: ['3'],
      startSequence: [],
      stopSequence: [],
    });
    expect(plain.mediaDevice).toBe('');
    expect('mediaDevice' in saveRequest(plain)).toBe(false);

    const set = { ...plain, mediaDevice: '8' };
    expect(saveRequest(set).mediaDevice).toBe('8');

    const loaded = draftFromActivity({
      id: '1',
      name: 'TV',
      order: 0,
      deviceIds: ['3'],
      mediaDevice: '8',
      startSequence: [],
      stopSequence: [],
    });
    expect(loaded.mediaDevice).toBe('8');
    expect(saveRequest({ ...loaded, mediaDevice: 'none' }).mediaDevice).toBe('none');
    expect(saveRequest({ ...loaded, mediaDevice: '' }).mediaDevice).toBe('');
  });
});
