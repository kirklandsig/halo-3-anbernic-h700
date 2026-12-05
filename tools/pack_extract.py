#!/usr/bin/env python3
"""Extract SPIR-V modules from a Halo 3 shader pack (port/shaders/shader_pack.h, version 3).

  pack_extract.py PACK OUT_DIR [MODULE_INDEX ...]   (no indices: print a size summary only)
"""
import os
import struct
import sys
import zlib

HEADER = struct.Struct('<24I')  # s_shader_pack_file_header (24 uint32 fields)
MODULE = struct.Struct('<6I')   # s_shader_pack_file_module


def main():
    pack, out = sys.argv[1], sys.argv[2]
    wanted = [int(x) for x in sys.argv[3:]]
    data = open(pack, 'rb').read()
    h = HEADER.unpack_from(data, 0)
    version = h[1]
    if version == 3:  # s_shader_pack_file_header_v3: abi_version after file_size; blob_offset is field 20
        module_count, module_offset, blob_offset = h[5], h[6], h[20]
    else:             # s_shader_pack_file_header (version 2)
        module_count, module_offset, blob_offset = h[4], h[5], h[13]
    modules = [MODULE.unpack_from(data, module_offset + i * MODULE.size) for i in range(module_count)]
    sizes = sorted(m[2] for m in modules)
    print(f'pack version {version}, {module_count} modules, SPIR-V bytes median {sizes[len(sizes) // 2]}, '
          f'p90 {sizes[len(sizes) * 9 // 10]}, max {sizes[-1]}, total {sum(sizes) >> 20} MB')
    os.makedirs(out, exist_ok=True)
    for i in wanted:
        off, csize, ssize = modules[i][0], modules[i][1], modules[i][2]
        spirv = zlib.decompress(data[blob_offset + off: blob_offset + off + csize])
        assert len(spirv) == ssize, (i, len(spirv), ssize)
        path = os.path.join(out, f'm{i}.spv')
        open(path, 'wb').write(spirv)
        print(f'module {i}: {ssize} bytes -> {path}')


if __name__ == '__main__':
    main()
