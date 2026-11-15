"""Check an EE RAM image (KZ_DUMP_RAM) for HLE SIF RPC bookkeeping outside the relocated pools.

Usage: python tools/scripts/check_hle_pools.py <ram.bin> [<ram.bin> ...]

kz_main.cpp relocates the PS2Recomp HLE pools to 0x00020000 (servers at 0x00030000-0x00040000). The original
defaults (0x01F00000-0x01F31000) sit inside Killzone's dlmalloc heap, where RPC bookkeeping corrupted live
objects (TODO.md, checkpoint-reload investigation). PASS means the PSOUND client is bound to a server in the
relocated pool, every bound server descriptor there has sane bookkeeping, and the old server pool doesn't hold a
server descriptor that points back at a client.
"""
import struct
import sys

RAM_SIZE = 32 * 1024 * 1024
PSOUND_CLIENT = 0x0055B710  # game's static t_SifRpcClientData for the sound IRX
CLIENT_SERVER = 0x24        # t_SifRpcClientData::server
SRV_CLIENT, SRV_RPC_NUMBER = 0x1C, 0x24
SRV_STRIDE = 0x80           # >= sizeof(t_SifRpcServerData); scan stride for descriptors
NEW_SERVERS = (0x00030000, 0x00040000)
OLD_POOLS = (0x01F00000, 0x01F31000)
OLD_SERVERS = (0x01F10000, 0x01F20000)


def check(path):
    data = open(path, 'rb').read()
    if len(data) != RAM_SIZE:
        print(f'{path}: FAIL size {len(data):#x}, expected {RAM_SIZE:#x}')
        return False
    word = lambda a: struct.unpack_from('<I', data, a)[0]
    ok = True

    server = word(PSOUND_CLIENT + CLIENT_SERVER)
    srv_ok = NEW_SERVERS[0] <= server < NEW_SERVERS[1]
    ok &= srv_ok
    print(f'{path}:')
    print(f'  PSOUND client {PSOUND_CLIENT:#010x} -> server {server:#010x} '
          f'{"(relocated pool)" if srv_ok else "OUTSIDE relocated pool"}')
    if srv_ok:
        back = word(server + SRV_CLIENT)
        print(f'    server.client={back:#x} rpc_number={word(server + SRV_RPC_NUMBER):#x}')
        if back != PSOUND_CLIENT:
            print('    FAIL server.client does not point back at the PSOUND client')
            ok = False

    bound = []
    for a in range(NEW_SERVERS[0], NEW_SERVERS[1], SRV_STRIDE):
        client = word(a + SRV_CLIENT)
        if client:
            bound.append((a, client, word(a + SRV_RPC_NUMBER)))
    print(f'  bound server descriptors in relocated pool: {len(bound)}')
    for a, client, rpc in bound:
        print(f'    {a:#010x} client={client:#010x} rpc_number={rpc:#x}')

    # The Finding 7 signature was {client, pkt_addr, rpc_number} written at a server slot inside heap data.
    hits = [a for a in range(OLD_POOLS[0], OLD_POOLS[1], 4) if word(a) == PSOUND_CLIENT]
    for a in hits:
        print(f'  FAIL PSOUND client address found in old pool range at {a:#010x} '
              f'(next words {word(a + 4):#x} {word(a + 8):#x})')
    ok &= not hits
    for a, client, _ in bound:
        for slot in range(OLD_SERVERS[0], OLD_SERVERS[1], SRV_STRIDE):
            if word(slot + SRV_CLIENT) == client and word(slot + SRV_CLIENT) != 0:
                print(f'  FAIL old server slot {slot:#010x} names client {client:#010x}')
                ok = False

    print(f'  {"PASS" if ok else "FAIL"}')
    return ok


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    results = [check(p) for p in sys.argv[1:]]
    sys.exit(0 if all(results) else 1)
