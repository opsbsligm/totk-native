"""Resource preservation, strict identity and allocation bounds. MIT."""
from pathlib import Path
import binascii
import struct
import sys
import unittest
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'tools'))
import deck_font_world as w
from deck_font_prompts import members


class WorldResources(unittest.TestCase):
    def test_sarc_roundtrip_preserves_members_names_and_unknown_bytes(self):
        files={'fcpx/ours.bfcpx':bytes(range(256)), 'scft/ours.bfotf':b'own synthetic font', 'unrelated':b'keep\0exact'}
        raw=w.sarc_pack(files)
        self.assertEqual({n:raw[a:b] for n,(a,b) in members(raw).items()},files)
        self.assertEqual(raw,w.sarc_pack(dict(reversed(list(files.items())))))
        for names in ({}, {'../escape':b''}, {'/absolute':b''}, {'nul\0name':b''}):
            with self.assertRaises(ValueError):w.sarc_pack(names)

    def test_font_reference_changes_only_the_selected_name(self):
        name=b'External_00.fcpx\0';name+=b'\0'*(-len(name)%4)
        section=struct.pack('<4sIII',b'fnl1',16+len(name),1,4)+name
        data=struct.pack('<4sHHIIHH',b'FLYT',0xfeff,20,0x9000000,20+len(section),1,0)+section
        result=w.world_font_ref(data)
        self.assertEqual(result,data.replace(b'External_00.fcpx',b'DeckWrld_00.fcpx'))
        with self.assertRaises(ValueError):w.world_font_ref(result)
        for broken in (data[:-1],b'',data[:12]):
            with self.assertRaises(ValueError):w.world_font_ref(broken)

    def test_all_do_command_variants_display_deck_face_buttons(self):
        # First two groups both highlight east. "Jump in" uses the second.
        groups = (
            ('T_B_00', 'T_X_00', 'T_Y_00'),
            ('T_B_01', 'T_X_02', 'T_Y_03'),
            ('T_A_01', 'T_X_01', 'T_Y_01'),
            ('T_A_02', 'T_B_02', 'T_Y_02'),
            ('T_A_03', 'T_B_03', 'T_X_03'),
        )

        def layout(panes, lookups=None):
            body = bytearray()
            for name, label in panes:
                section = bytearray(176)
                struct.pack_into('<4sI4x24s', section, 0, b'txt1', len(section), name.encode())
                struct.pack_into('<I', section, 100, 168)
                struct.pack_into('<I', section, 128, 172)
                section[168:172] = (label + '\0').encode('utf-16-le')
                section[172:174] = b'*\0'
                if lookups and name in lookups:
                    call = lookups[name].encode().ljust(8, b'\0')
                    section.extend(call)
                    struct.pack_into('<I', section, 128, 176)
                    struct.pack_into('<I', section, 4, len(section))
                body.extend(section)
            return struct.pack('<4sHHIIHH', b'FLYT', 0xfeff, 20, 0x9000000,
                               20 + len(body), len(panes), 0) + body

        originals = ('BXY', 'BXY', 'AXY', 'ABY', 'ABX')
        replacements = ('AXY', 'AXY', 'BXY', 'BAY', 'BAX')
        original = [pane for names, labels in zip(groups, originals) for pane in zip(names, labels)]
        expected = [pane for names, labels in zip(groups, replacements) for pane in zip(names, labels)]
        unrelated = [('T_GuideA_01', 'A'), ('T_Plus_00', '+')]
        keys = {'A': '=T_A_01', 'B': '=T_B_00', 'X': '=T_X_00', 'Y': '=T_Y_00'}
        self.assertEqual(w.dim_letters(layout(original + unrelated)),
                         layout(expected + unrelated, lookups={name: keys[label] for name, label in expected}))
        with self.assertRaisesRegex(ValueError, 'Unexpected dim button text lookup'):
            w.dim_letters(layout(original, lookups={'T_B_00': '=other'}))
        for invalid in (original[1:], original + [original[0]], [('T_B_00', 'A')] + original[1:]):
            with self.subTest(panes=len(invalid)):
                with self.assertRaises(ValueError):
                    w.dim_letters(layout(invalid))

    def test_allocations_change_only_requested_existing_entries(self):
        names=['Font/a.bfarc','Font/b.bfarc','unrelated']
        entries=sorted((binascii.crc32(n.encode()),0x12000+i) for i,n in enumerate(names))
        raw=b'RESTBL'+struct.pack('<4I',1,64,len(entries),0)+b''.join(struct.pack('<2I',*x) for x in entries)
        result=w.allocation_table(raw,{'Font/a.bfarc.zs':0x20000})
        self.assertEqual(len(raw),len(result))
        for i,(crc,size) in enumerate(entries):
            self.assertEqual(struct.unpack_from('<2I',result,22+8*i),(crc,size+(0x20000 if crc==binascii.crc32(names[0].encode()) else 0)))
        for growth in ({'missing.zs':1},{'Font/a.bfarc.zs':0},{'Font/a.bfarc.zs':2**20+1}):
            with self.assertRaises(ValueError):w.allocation_table(raw,growth)
        for broken in (raw[:-1],b'',raw[:20]):
            with self.assertRaises(ValueError):w.allocation_table(broken,{'Font/a.bfarc.zs':1})

    def test_unknown_common_is_refused_before_layout_read(self):
        with self.assertRaisesRegex(ValueError,'Unsupported original Common'):w.common_archive(b'unknown',b'not a layout')
