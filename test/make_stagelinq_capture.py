#!/usr/bin/env python3
"""Writes test/stagelinq_capture.txt: a replay file built with struct, independent of the C encoders.

Lines: "<ms> S|B <hex>" (StateMap, BeatInfo payloads). Run: python3 test/make_stagelinq_capture.py
"""
import struct

def s(text):
    raw = text.encode("utf-16-be")
    return struct.pack(">I", len(raw)) + raw

def state(name, js):
    return b"smaa" + struct.pack(">I", 0x7D2) + s(name) + s(js)

def beat(beat_pos, bpm):
    return struct.pack(">IQI", 0, 123456789, 1) + struct.pack(">ddd", beat_pos, 400.0, bpm) + struct.pack(">d", 0.0)

lines = [
    (0, "S", state("/Engine/Deck1/Track/SongLoaded", '{"state":true,"type":1}')),
    (0, "S", state("/Engine/Deck1/Track/SongName", '{"string":"Test Song","type":8}')),
    (0, "S", state("/Engine/Deck1/Track/ArtistName", '{"string":"Test Artist","type":8}')),
    (0, "S", state("/Engine/Deck1/Track/CurrentBPM", '{"type":0,"value":120.0}')),
    (0, "B", beat(8.0, 120.0)),
    (0, "S", state("/Engine/Deck1/ExternalMixerVolume", '{"type":0,"value":1.0}')),
    (0, "S", state("/Engine/Deck1/DeckIsMaster", '{"state":true,"type":1}')),
    (0, "S", state("/Engine/Deck1/Play", '{"state":true,"type":1}')),
    (500, "B", beat(9.0, 120.0)),
    (1000, "B", beat(10.0, 120.0)),
    (1500, "B", beat(11.0, 120.0)),
    (2000, "B", beat(12.0, 120.0)),
]
with open("test/stagelinq_capture.txt", "w") as f:
    f.write("# StageLinQ capture: <ms> S|B <hex>. Made by test/make_stagelinq_capture.py\n")
    for ms, k, data in lines:
        f.write(f"{ms} {k} {data.hex()}\n")
