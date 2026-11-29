# LAN edition: the program's name "Halo 2" in place of "Halo 2 for Windows Vista" (version information and the Game
# Explorer definitions); the Authenticode signature, no longer valid, is removed and the PE checksum recomputed
import struct, sys
src, out = sys.argv[1], sys.argv[2]
d = bytearray(open(src, 'rb').read())
old = 'Halo 2 for Windows Vista'.encode('utf-16-le')
new = 'Halo 2'.encode('utf-16-le')
count = {'xml': 0, 'version': 0}
i = d.find(old)
while i >= 0:
    after = d[i + len(old):i + len(old) + 4]
    if after == '</'.encode('utf-16-le'):
        # XML text: the shorter name, the closing tag, then spaces where the rest was (whitespace between elements)
        end = d.find('>'.encode('utf-16-le'), i) + 2
        tag = bytes(d[i + len(old):end])
        d[i:end] = new + tag + ' '.encode('utf-16-le') * ((len(old) - len(new)) // 2)
        count['xml'] += 1
    else:
        # a version information String (FileDescription, ProductName): wLength, wValueLength, wType, key, padding, value.
        # Shorter value, same structure size
        header = None
        for key in ('FileDescription', 'ProductName'):
            k = (key + '\0').encode('utf-16-le')
            key_offset = i - len(k)
            while key_offset > i - len(k) - 4 and d[key_offset:key_offset + len(k)] != k:
                key_offset -= 2
            if d[key_offset:key_offset + len(k)] == k:
                header = key_offset - 6
        assert header is not None, hex(i)
        w_length, w_value_length, w_type = struct.unpack_from('<HHH', d, header)
        assert w_type == 1 and w_value_length == len(old) // 2 + 1, (hex(header), w_length, w_value_length, w_type)
        struct.pack_into('<H', d, header + 2, len(new) // 2 + 1)
        d[i:i + len(old) + 2] = new + b'\0' * (len(old) - len(new) + 2)
        count['version'] += 1
    i = d.find(old, i + 2)
print(count)

pe = struct.unpack_from('<I', d, 0x3C)[0]
opt = pe + 24
security = opt + 96 + 4 * 8
cert_offset, cert_size = struct.unpack_from('<II', d, security)
if cert_offset and cert_offset + cert_size == len(d):
    del d[cert_offset:]
struct.pack_into('<II', d, security, 0, 0)

# PE checksum
struct.pack_into('<I', d, opt + 64, 0)
checksum = 0
data = bytes(d) + b'\0' * (len(d) % 2)
for (word,) in struct.iter_unpack('<H', data):
    checksum += word
    checksum = (checksum & 0xFFFF) + (checksum >> 16)
checksum = (checksum & 0xFFFF) + (checksum >> 16)
struct.pack_into('<I', d, opt + 64, (checksum + len(d)) & 0xFFFFFFFF)
open(out, 'wb').write(d)
