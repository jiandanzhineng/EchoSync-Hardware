"""Select the next segment's PCM profile on an EchoSync recorder over BLE."""
import argparse
import asyncio
from bleak import BleakClient, BleakScanner

PROFILE_UUID = '10cd0010-8a31-4a60-9188-42f47f55ae10'
VOICE_UUID = "10cd0011-8a31-4a60-9188-42f47f55ae10"
PROFILES = {
    1: '16 kHz / 16-bit / 2x (soft-limited)',
    2: '16 kHz / 16-bit / 3x (soft-limited)',
    3: '24 kHz / 16-bit / 2x (soft-limited)',
    4: '24 kHz / 16-bit / 3x (soft-limited)',
    5: '16 kHz / 24-bit / 1x (raw postprocess)',
    6: '24 kHz / 24-bit / 1x (raw postprocess)',
}

async def select(profile=None, address=None, voice_only=None):
    devices = await BleakScanner.discover(timeout=3)
    choices = [d for d in devices if (d.address.lower() == address.lower() if address else
                                       (d.name or '').lower().startswith('echosync'))]
    if len(choices) != 1:
        raise RuntimeError('Choose one EchoSync device with --address: ' + ', '.join(d.address for d in choices))
    async with BleakClient(choices[0], winrt={'use_cached_services':False}) as client:
        if voice_only is not None:
            if voice_only != 'status':
                desired = b'1' if voice_only == 'on' else b'0'
                await client.write_gatt_char(VOICE_UUID, desired, response=True)
            actual = bytes(await client.read_gatt_char(VOICE_UUID, use_cached=False))
            if actual not in (b'0', b'1') or (voice_only != 'status' and actual != desired):
                raise RuntimeError('Voice-only setting readback failed')
            print('Voice-only ' + ('ON' if actual == b'1' else 'OFF'), flush=True)
        if profile is None:
            return
        await client.write_gatt_char(PROFILE_UUID, str(profile).encode(), response=True)
        stored = int(await client.read_gatt_char(PROFILE_UUID, use_cached=False))
        if stored != profile:
            raise RuntimeError('Profile readback differs')
        print(f'{choices[0].name}: next recording uses {PROFILES[stored]}, fixed gain.', flush=True)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile', nargs='?', type=int, choices=PROFILES, help=str(PROFILES))
    parser.add_argument('--address')
    parser.add_argument('--voice-only', choices=('on', 'off', 'status'))
    args = parser.parse_args()
    if args.profile is None and args.voice_only is None:
        parser.error('Provide a PCM profile or --voice-only')
    asyncio.run(select(args.profile, args.address, args.voice_only))
