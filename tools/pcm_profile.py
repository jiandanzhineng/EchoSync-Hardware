"""Select the next segment's PCM profile on an EchoSync recorder over BLE."""
import argparse
import asyncio
from bleak import BleakClient, BleakScanner

PROFILE_UUID = '10cd0010-8a31-4a60-9188-42f47f55ae10'
PROFILES = {1:'16 kHz / 2x', 2:'16 kHz / 3x', 3:'24 kHz / 2x', 4:'24 kHz / 3x'}

async def select(profile, address=None):
    devices = await BleakScanner.discover(timeout=3)
    choices = [d for d in devices if (d.address.lower() == address.lower() if address else
                                       (d.name or '').lower().startswith('echosync'))]
    if len(choices) != 1:
        raise RuntimeError('Choose one EchoSync device with --address: ' + ', '.join(d.address for d in choices))
    async with BleakClient(choices[0], winrt={'use_cached_services':False}) as client:
        await client.write_gatt_char(PROFILE_UUID, str(profile).encode(), response=True)
        stored = int(await client.read_gatt_char(PROFILE_UUID, use_cached=False))
        if stored != profile:
            raise RuntimeError('Profile readback differs')
        print(f'{choices[0].name}: next recording uses {PROFILES[stored]}, fixed gain.', flush=True)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile', type=int, choices=PROFILES, help=str(PROFILES))
    parser.add_argument('--address')
    args = parser.parse_args()
    asyncio.run(select(args.profile, args.address))
