#
# Distributed under the Boost Software License, Version 1.0. (See accompanying
# file LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
#
"""The types of td_api.tl and an object of any of them, which the server accepts from TDLib, for the order test."""
import re


class Constructor:
    """An object or a function of td_api.tl: fields is a list of (name, type), nullable are the names of the fields,
    which TDLib can leave out."""

    def __init__(self, name, fields, result, nullable, is_function):
        self.name, self.fields, self.result = name, fields, result
        self.nullable, self.is_function = nullable, is_function


class Schema:
    def __init__(self, path):
        self.constructors = {}  # name -> Constructor, objects and functions
        self.types = {}  # name of an abstract type -> names of its constructors
        is_function, docs, last = False, {}, None
        for line in open(path, encoding='utf-8'):
            line = line.strip()
            if line == '---functions---':
                is_function = True
            elif line.startswith('//'):
                for part in re.split(r'(?=@\w+ )', line[2:]):
                    match = re.match(r'@(\w+) (.*)', part)
                    if match:
                        last = match.group(1)
                        docs[last] = match.group(2)
                    elif last is not None:
                        docs[last] += ' ' + part.strip('- ')
            elif line.endswith(';') and ' = ' in line and '{' not in line and '?' not in line:
                head, result = line[:-1].split(' = ')
                name, *fields = head.split()
                fields = [tuple(field.split(':', 1)) for field in fields]
                nullable = {field for field, _ in fields if re.search(
                    r'may be null|\bnull if\b|; ?null\b', docs.get('param_' + field, docs.get(field, '')))}
                self.constructors[name] = Constructor(name, fields, result, nullable, is_function)
                if not is_function:
                    self.types.setdefault(result, []).append(name)
                docs, last = {}, None

    def objects(self, result):
        return self.types[result]


class Builder:
    """Builds objects of TDLib with every field, which TDLib always sends. get_value(constructor, field, type) gives
    the value of a field or None for the default one; choices maps an abstract type to the name of its constructor;
    filled is the set of the constructors, which get also the fields, which TDLib can leave out."""

    def __init__(self, schema, get_value, choices, filled):
        self.schema, self.get_value, self.choices, self.filled = schema, get_value, choices, filled

    def make(self, name, _stack=(), /, **fields):
        """The object of a constructor or of an abstract type; fields replaces the default values."""
        if name not in self.schema.constructors:
            name = self.choices.get(name) or self.schema.types[name][0]
        constructor = self.schema.constructors[name]
        unknown = set(fields) - {field for field, _ in constructor.fields}
        assert not unknown, 'td_api.tl has no fields %s in %s' % (sorted(unknown), name)
        result = {'@type': name}
        for field, field_type in constructor.fields:
            if field in fields:
                value = fields[field]  # None for an absent object
            elif field in constructor.nullable and name not in self.filled:
                continue
            else:
                value = self.value(constructor, field, field_type, _stack + (name,))
            if value is not None:
                result[field] = value
        return result

    def value(self, constructor, field, field_type, stack):
        value = self.get_value(constructor.name, field, field_type)
        if value is not None:
            return value
        if field_type.startswith('vector<'):
            item = field_type[len('vector<'):-1]
            if item in ('string', 'bytes', 'int32', 'int53', 'int64'):
                return [self.value(constructor, field, item, stack)]
            name = self.name(item)
            return [] if item.startswith('vector<') or name in stack else [self.make(name, stack)]
        name = self.name(field_type)
        if name is None:
            raise ValueError('no value of the type %s of the field %s of %s' % (field_type, field, constructor.name))
        # an object inside of itself can always be absent
        return None if name in stack else self.make(name, stack)

    def name(self, type_name):
        if type_name in self.schema.constructors:
            return type_name
        # a concrete type is written with a small letter, and its only constructor has the same name
        if type_name in self.schema.types:
            return self.choices.get(type_name) or self.schema.types[type_name][0]
        return None
