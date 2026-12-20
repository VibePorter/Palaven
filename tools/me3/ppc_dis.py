"""Disassemble the loaded image: dis.py <image> <addr> <count_before> <count_after> [...more addr]"""
import sys, capstone
img = open(sys.argv[1], 'rb').read()
md = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_64 | capstone.CS_MODE_BIG_ENDIAN)
args = sys.argv[2:]
for i in range(0, len(args), 3):
    a, before, after = int(args[i], 16), int(args[i + 1]), int(args[i + 2])
    start = a - 4 * before
    print(f'--- {a:08X}')
    for k in range(before + after):
        ea = start + 4 * k
        code = img[ea - 0x82000000: ea - 0x82000000 + 4]
        ins = list(md.disasm(code, ea))
        txt = f'{ins[0].mnemonic} {ins[0].op_str}' if ins else f'.long 0x{code.hex()}'
        print(f'{"=>" if ea == a else "  "} {ea:08X}: {txt}')
