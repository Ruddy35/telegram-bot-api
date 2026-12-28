#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""A codec of TL objects, made from the scheme of Telegram, for the fake Telegram server of test/restart/world.py: it
decodes every query of TDLib and encodes every object, so that no answer is written in bytes by hand. An object is a
dictionary {'_': <name>, <field>: <value>}; the flags are computed, a field, which isn't there or is None, is absent."""
import re
import struct

BOOL_TRUE = 0x997275b5
BOOL_FALSE = 0xbc799737
VECTOR = 0x1cb5c415
RPC_ERROR = 0x2144ca19


def is_absent(value):
    return value is None or value is False  # not 0


class Scheme:
    def __init__(self, path):
        self.by_id = {}
        self.by_name = {}
        with open(path) as f:
            for line in f:
                match = re.match(r'^([\w.]+)#([0-9a-f]+) ?(.*) = ([\w. <>]+);', line)
                if match is None or '{t:Type}' in line:
                    continue
                fields = []  # (name, type, name of the field with the flags or None, bit)
                for field in match.group(3).split():
                    if field.startswith('{'):
                        continue
                    name, tl_type = field.split(':', 1)
                    flag = re.match(r'(\w+)\.(\d+)\?(.*)', tl_type)
                    fields.append((name, flag.group(3), flag.group(1), int(flag.group(2))) if flag else
                                  (name, tl_type, None, 0))
                constructor = (match.group(1), int(match.group(2), 16), fields, {field[0] for field in fields} | {'_'})
                self.by_id[constructor[1]] = self.by_name[constructor[0]] = constructor

    # ---------------------------------------------------------------- encoding
    def encode(self, value):
        """Serializes an object, a list of objects, a bool or an error {'_': 'rpc_error', 'code': ..., 'text': ...}."""
        out = []
        if isinstance(value, list):
            out.append(struct.pack('<II', VECTOR, len(value)))
            for item in value:
                self._encode_object(item, out)
        elif isinstance(value, dict) and value['_'] == 'rpc_error':
            out.append(struct.pack('<Ii', RPC_ERROR, value['code']))
            self._encode_value('string', value['text'], out)
        else:
            self._encode_object(value, out)
        return b''.join(out)

    def _encode_object(self, value, out):
        if isinstance(value, bool):
            out.append(struct.pack('<I', BOOL_TRUE if value else BOOL_FALSE))
            return
        name, constructor_id, fields, field_names = self.by_name[value['_']]
        assert field_names.issuperset(value), (name, set(value) - field_names)
        out.append(struct.pack('<I', constructor_id))
        for field, tl_type, flags, _ in fields:
            if tl_type == '#':
                bits = 0
                for other, _, other_flags, bit in fields:
                    if other_flags == field and not is_absent(value.get(other)):
                        bits |= 1 << bit
                out.append(struct.pack('<I', bits))
            elif flags is None:
                self._encode_value(tl_type, value[field], out)
            elif tl_type != 'true' and not is_absent(value.get(field)):
                self._encode_value(tl_type, value[field], out)

    def _encode_value(self, tl_type, value, out):
        if tl_type == 'int':
            out.append(struct.pack('<i', value))
        elif tl_type == 'long':
            out.append(struct.pack('<Q', value & (2 ** 64 - 1)))
        elif tl_type == 'double':
            out.append(struct.pack('<d', value))
        elif tl_type in ('string', 'bytes'):
            value = value.encode() if isinstance(value, str) else value
            head = bytes([len(value)]) if len(value) < 254 else b'\xfe' + struct.pack('<I', len(value))[:3]
            out.append(head + value + b'\0' * (-(len(head) + len(value)) % 4))
        elif tl_type.lower().startswith('vector<'):
            out.append(struct.pack('<II', VECTOR, len(value)))
            for item in value:
                self._encode_value(tl_type[7:-1], item, out)
        else:
            self._encode_object(value, out)

    # ---------------------------------------------------------------- decoding
    def decode(self, data):
        value, end = self._decode_object(data, 0)
        assert end == len(data), 'the query has %d more bytes: %r' % (len(data) - end, value)
        return value

    def _decode_object(self, data, pos):
        constructor_id, = struct.unpack_from('<I', data, pos)
        pos += 4
        if constructor_id in (BOOL_TRUE, BOOL_FALSE):
            return constructor_id == BOOL_TRUE, pos
        name, _, fields, _ = self.by_id[constructor_id]
        result = {'_': name}
        for field, tl_type, flags, bit in fields:
            if tl_type == '#':
                result[field], = struct.unpack_from('<I', data, pos)
                pos += 4
            elif flags is not None and not (result[flags] >> bit) & 1:
                continue
            elif tl_type == 'true':
                result[field] = True
            else:
                result[field], pos = self._decode_value(tl_type, data, pos)
        return result, pos

    def _decode_value(self, tl_type, data, pos):
        if tl_type == 'int':
            return struct.unpack_from('<i', data, pos)[0], pos + 4
        if tl_type == 'long':
            return struct.unpack_from('<q', data, pos)[0], pos + 8
        if tl_type == 'double':
            return struct.unpack_from('<d', data, pos)[0], pos + 8
        if tl_type in ('string', 'bytes'):
            size, head = data[pos], 1
            if size == 254:
                size, head = int.from_bytes(data[pos + 1:pos + 4], 'little'), 4
            value = data[pos + head:pos + head + size]
            return value.decode() if tl_type == 'string' else value, pos + (head + size + 3) // 4 * 4
        if tl_type.lower().startswith('vector<'):
            constructor_id, count = struct.unpack_from('<II', data, pos)
            assert constructor_id == VECTOR
            pos += 8
            result = []
            for _ in range(count):
                item, pos = self._decode_value(tl_type[7:-1], data, pos)
                result.append(item)
            return result, pos
        return self._decode_object(data, pos)
