"""F1 > People & Pokémon distance, City detail distance's generator (tools/za/pop_in.py) on a synthetic scene, no game data: only the
OuterPlayerTrigger cylinders, the streaming groups' two distances and the city blocks' areas are scaled - an
InnerPlayerTrigger, the short distances of single sounds, the "always there" 10000 and the opening's wider areas stay,
and so does every other byte; a scene's path comes back from its pack's name, another's from the name the first one gives
it, and a city block's from its own."""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'za'))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lod_mod  # noqa: E402
import pop_in  # noqa: E402
from test_draw_dist import FB  # noqa: E402


def named(name):
    return FB().finish([('str', name)])


def shape(radius, height):  # (a collision component's blob, with the shape's record as the game writes it)
    return struct.pack('<2I', 8, 0) + pop_in.SHAPE + struct.pack('<3f2f3f', 0, 0, 0, radius, height, 0, 0, 0)


def trigger(name, radius, height):
    return [('str', 'trinity_SceneObject'), ('bytes', named(name)),
            ('tvec', [[('str', 'trinity_CollisionComponent'), ('bytes', shape(radius, height)), None]])]


def group(load, unload):
    b = FB().finish([('str', 'a_group'), ('f32', 1.0), ('f32', load), ('f32', unload)])
    return [('str', 'trinity_GridStremingGroup'), ('bytes', b), None]


def block(load, unload):  # (as in the game's files: shape, centre, half the sizes to load and to unload, turn)
    b = struct.pack('<I8Hi3xB', 20, 0, 14, 64, 7, 8, 20, 36, 52, 14, 2)
    b += struct.pack('<14f', -900, 0, -700, load, load, load, 0, unload, unload, unload, 0, 0, 0, 0)
    return [('str', 'trinity_ConditionalStreamingGroup'), None,
            ('tvec', [[('str', 'trinity_ConditionalStreamingArea'), ('bytes', b), None]])]


def scene(objects, extra='', name='a_scene'):
    return FB().finish([('str', name), None, None, ('str', extra), ('tvec', objects)])


def main():
    d = scene([trigger('OuterPlayerTrigger', 50, 60), trigger('InnerPlayerTrigger', 25, 60), group(70, 75),
               group(10, 15), group(10000, 10000)])
    out, n, g = pop_in.scale_scene(d, 2, 3)
    assert (n, g) == (1, 1), (n, g)
    assert len(out) == len(d)
    diff = {i & ~3 for i in range(len(d)) if d[i] != out[i]}
    got = sorted((struct.unpack_from('<f', d, i)[0], struct.unpack_from('<f', out, i)[0]) for i in diff)
    assert got == [(50, 100), (60, 120), (70, 210), (75, 225)], got
    assert pop_in.scale_scene(d, 1, 1)[0] == d

    d = scene([block(200, 205), block(400, 450), group(70, 75)])
    out, n, g = pop_in.scale_scene(d, 1, 1, 3)
    assert (n, g) == (0, 1) and len(out) == len(d), (n, g)
    diff = {i & ~3 for i in range(len(d)) if d[i] != out[i]}
    got = sorted((struct.unpack_from('<f', d, i)[0], struct.unpack_from('<f', out, i)[0]) for i in diff)
    assert got == [(200, 600)] * 3 + [(205, 615)] * 3, got

    main_path = 'world/ik_scene/parts/common_resident_/common_resident_0.trscn'
    other = 'world/ik_scene/parts/near_spawner_/near_spawner_0.trscn'
    h, o = lod_mod.fnv(main_path), lod_mod.fnv(other)
    scenes = {h: scene([], '../near_spawner_/near_spawner.trscn'), o: scene([])}
    pack = 'arc/' + main_path.replace('/', '') + '.trpak'
    known = pop_in.scene_paths(scenes, [(pack, {h, o})], log=lambda *a: None)
    assert known == {h: main_path, o: other}, known
    night = 'world/ik_scene/parts/t1_nb1_bk03_/t1_nb1_bk03_0.trscn'
    scenes[lod_mod.fnv(night)] = scene([block(200, 205)], name='t1_nb1_bk03')
    known = pop_in.scene_paths(scenes, [(pack, set(scenes))], log=lambda *a: None)
    assert known == {h: main_path, o: other, lod_mod.fnv(night): night}, known

    f = lambda name: pop_in.limits(f'world/x_/{name}_0.trscn', 2, 3)
    assert f('t1_1_placement_npc_spawner_') == (2, 2, 3) and f('t1_1_pokemon_streaming_') == (2, 2, 3)
    assert f('t1_1_waza_gimmik_') == (1.5, 1.5, 3) and f('t1_1_item_ball_streaming_') == (1.5, 1.5, 3)
    assert f('t1_1_random_pop_item_spawner_') == (1, 1, 3) and f('t1_a1_b2_medal_spawner_') == (1, 1, 3)
    assert f('t1_1_dim_battle_3_') == (1, 2, 3) and f('t1_1_streaming_m_') == (2, 2, 3)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'runtime', 'settings.h'), encoding='utf-8') as h:
        assert f'#define POPIN_RULES {pop_in.REVISION} ' in h.read()
    print('ok')


if __name__ == '__main__':
    main()
