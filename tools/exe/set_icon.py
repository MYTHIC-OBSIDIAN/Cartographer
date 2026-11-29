# LAN edition: halo2.exe's icon from an .ico: the resources are rebuilt with the .ico's images in place of the exe's icons
# (every RT_ICON, and RT_GROUP_ICON 101 in each of its languages), in a new section the resource directory points to
#   python3 set_icon.py in.exe icon.ico out.exe
import struct, sys, pefile
src, ico_path, out = sys.argv[1:4]
pe = pefile.PE(src)
RT_ICON, RT_GROUP_ICON = 3, 14

# the resource tree: {type key: {name key: {lang: bytes}}}, keys an int id or a str name
def key(entry):
    return entry.name.string.decode('utf-16-le' if False else 'latin-1') if entry.name else entry.id
tree = {}
for t in pe.DIRECTORY_ENTRY_RESOURCE.entries:
    for n in t.directory.entries:
        for l in n.directory.entries:
            data = pe.get_data(l.data.struct.OffsetToData, l.data.struct.Size)
            tree.setdefault(key(t), {}).setdefault(key(n), {})[l.id] = (data, l.data.struct.CodePage)
group_languages = sorted(tree[RT_GROUP_ICON][101].keys())

# the .ico's images
ico = open(ico_path, 'rb').read()
_, kind, count = struct.unpack_from('<HHH', ico, 0)
assert kind == 1
icons = {}
group = struct.pack('<HHH', 0, 1, count)
for i in range(count):
    w, h, colours, reserved, planes, bits, size, offset = struct.unpack_from('<BBBBHHII', ico, 6 + 16 * i)
    icons[i + 1] = {1024: (ico[offset:offset + size], 0)}
    group += struct.pack('<BBBBHHIH', w, h, colours, reserved, planes or 1, bits, size, i + 1)
tree[RT_ICON] = icons
tree[RT_GROUP_ICON] = {101: {language: (group, 0) for language in group_languages}}

# serialize: directories, name strings, data entries, data
def sorted_keys(d):
    return sorted([k for k in d if isinstance(k, str)], key=lambda s: s.upper()) + sorted(k for k in d if isinstance(k, int))
directories, strings, entries, datas = [], {}, [], []
def layout():
    # directory sizes
    size = 0
    plan = []
    def directory(d, depth):
        nonlocal size
        node = {'offset': size, 'keys': sorted_keys(d), 'children': []}
        size += 16 + 8 * len(node['keys'])
        plan.append(node)
        for k in node['keys']:
            node['children'].append(directory(d[k], depth + 1) if depth < 2 else ('leaf', d[k]))
        return node
    root = directory(tree, 0)
    return root, plan, size
root, plan, dir_size = layout()
string_blob = bytearray(); string_offsets = {}
for t in tree:
    for k in [t] + list(tree[t].keys()):
        if isinstance(k, str) and k not in string_offsets:
            string_offsets[k] = dir_size + len(string_blob)
            string_blob += struct.pack('<H', len(k)) + k.encode('utf-16-le')
while len(string_blob) % 4: string_blob += b'\0'
leaves = []
def collect(node):
    for child in node['children']:
        if isinstance(child, tuple): leaves.append(child[1])
        else: collect(child)
collect(root)
entries_offset = dir_size + len(string_blob)
data_offset = entries_offset + 16 * len(leaves)

section_rva = (pe.OPTIONAL_HEADER.SizeOfImage + 0xFFF) & ~0xFFF
blob = bytearray(data_offset)
data = bytearray()
leaf_index = 0
def write(node):
    global leaf_index
    named = sum(isinstance(k, str) for k in node['keys'])
    struct.pack_into('<IIHHHH', blob, node['offset'], 0, 0, 0, 0, named, len(node['keys']) - named)
    for i, (k, child) in enumerate(zip(node['keys'], node['children'])):
        e = node['offset'] + 16 + 8 * i
        name = (0x80000000 | string_offsets[k]) if isinstance(k, str) else k
        if isinstance(child, tuple):
            target = entries_offset + 16 * leaf_index
            payload, codepage = child[1]
            while len(data) % 8: data.append(0)
            struct.pack_into('<IIII', blob, target, section_rva + data_offset + len(data), len(payload), codepage, 0)
            data.extend(payload)
            leaf_index += 1
            struct.pack_into('<II', blob, e, name, target)
        else:
            struct.pack_into('<II', blob, e, name, 0x80000000 | child['offset'])
            write(child)
write(root)
blob[dir_size:dir_size + len(string_blob)] = string_blob
blob += data

# the new section after the last
d = bytearray(pe.__data__)
fa, sa = pe.OPTIONAL_HEADER.FileAlignment, pe.OPTIONAL_HEADER.SectionAlignment
raw_size = (len(blob) + fa - 1) & ~(fa - 1)
raw_offset = (len(d) + fa - 1) & ~(fa - 1)
d.extend(b'\0' * (raw_offset - len(d)))
d.extend(blob + b'\0' * (raw_size - len(blob)))
nt = pe.DOS_HEADER.e_lfanew
sections = nt + 24 + pe.FILE_HEADER.SizeOfOptionalHeader
count = pe.FILE_HEADER.NumberOfSections
header = sections + 40 * count
assert header + 40 <= pe.OPTIONAL_HEADER.SizeOfHeaders and not any(d[header:header + 40])
struct.pack_into('<8sIIIIIIHHI', d, header, b'.rsrc2', len(blob), section_rva, raw_size, raw_offset, 0, 0, 0, 0, 0x40000040)
struct.pack_into('<H', d, nt + 6, count + 1)
opt = nt + 24
struct.pack_into('<I', d, opt + 56, (section_rva + len(blob) + sa - 1) & ~(sa - 1))	# SizeOfImage
struct.pack_into('<I', d, opt + 8, struct.unpack_from('<I', d, opt + 8)[0] + raw_size)	# SizeOfInitializedData
struct.pack_into('<II', d, opt + 96 + 8 * 2, section_rva, len(blob))	# resource directory
# checksum
struct.pack_into('<I', d, opt + 64, 0)
c = 0
for (w,) in struct.iter_unpack('<H', bytes(d) + b'\0' * (len(d) % 2)):
    c += w; c = (c & 0xFFFF) + (c >> 16)
c = (c & 0xFFFF) + (c >> 16)
struct.pack_into('<I', d, opt + 64, (c + len(d)) & 0xFFFFFFFF)
open(out, 'wb').write(d)
print(f'{count} icons, resources {len(blob)} bytes in .rsrc2 @ rva {section_rva:#x}')
