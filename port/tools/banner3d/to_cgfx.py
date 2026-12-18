"""The banner's glTF scene to CGFX (to_cgfx.convert), with skyfloogle/pycgfx
(MIT, in pycgfx/, at its commit 6c2e0cd: the hardware-tested 1f78850 and its
licence), plus what a real HOME Menu needs. pycgfx's two libraries, Pillow and
gltflib, are swapped for the small standard-library stand-ins in shims/
(GabeSud0/pokeplatinum-3ds's, GPL-3.0), so this needs no packages.

The fixes, as found on hardware by daaaaavia/CBC-for-YANBF (MIT) and listed
by GabeSud0/pokeplatinum-3ds; written here for this project:
  1. every mesh names its node's bone (some banners crash without it);
  2. the bone lookup tree is rebuilt after pycgfx sorts the translucent
     bones to the end (else a lookup finds the wrong bone and the HOME Menu
     crashes);
  3. BLEND materials are marked translucent (pycgfx leaves them opaque);
  4. materials are unlit, texture x material colour, whatever the HOME
     Menu's lights are;
  5. the animation loops, each curve over its own keys;
  6. the bone "autorotate", which holds the scene, turns around y once per
     10 s, undoing the HOME Menu's own spin of a banner's model;
  7. a bone whose name ends "_spin" turns once around its own y over the
     animation (the Kyurem's turntable), as one linear curve: glTF's
     rotations would become Euler keys that jump at 180 degrees;
  8. the two hashes pycgfx writes in each material (Python's hash() of a
     tuple of numbers) are worked out as a 64-bit CPython does, on any
     Python, so the same scene always makes the same CGFX
     (pokeplatinum-3ds's fix).
  9. the cards (the vortex and the title) are billboards: the HOME Menu
     spins a banner's model faster when the upper screen is moved, and the
     autorotate only undoes its steady spin; a billboard bone faces the
     camera whatever its parents' turn, so only the Kyurem spins. The cards
     are drawn around their bone at the scene's centre, on the spin axis;
  10. the "_spin" turntable starts at SPIN_START (a quarter turn
     counter-clockwise, seen from above: it looked better on hardware)."""
import importlib.util
import itertools
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PYCGFX = os.path.join(HERE, "pycgfx")
CGFX_LIMIT = 0x80000          # the HOME Menu's limit for a banner's CGFX
FRAMES_PER_SECOND = 60.0      # pycgfx's animation frames
BILLBOARDS = ("vortex", "title")   # (9.) the bones of the cards
SPIN_START = math.pi / 2           # (10.) radians around y, counter-clockwise seen from above


def _batched(iterable, n):
    # itertools.batched (Python 3.12), which pycgfx calls, for 3.10 and 3.11
    it = iter(iterable)
    while True:
        batch = tuple(itertools.islice(it, n))
        if not batch:
            return
        yield batch


_MASK64 = (1 << 64) - 1
_HASH_MODULUS = (1 << 61) - 1
_XXPRIME_1, _XXPRIME_2, _XXPRIME_5 = 11400714785074694791, 14029467366897019727, 2870177450012600261


def hash64(value):
    """hash(value) as a 64-bit CPython (3.8 and later) works it out, for
    integers and tuples of them (8.)."""
    if type(value) is int:
        h = value % _HASH_MODULUS if value >= 0 else -(-value % _HASH_MODULUS)
        return -2 if h == -1 else h
    if type(value) is tuple:
        acc = _XXPRIME_5
        for item in value:
            acc = (acc + (hash64(item) & _MASK64) * _XXPRIME_2) & _MASK64
            acc = ((acc << 31) | (acc >> 33)) & _MASK64
            acc = (acc * _XXPRIME_1) & _MASK64
        acc = (acc + (len(value) ^ (_XXPRIME_5 ^ 3527539))) & _MASK64
        if acc == _MASK64:
            return 1546275796
        return acc - (1 << 64) if acc >= 1 << 63 else acc
    raise TypeError(f"hash64: {type(value).__name__}")


def load_pycgfx():
    if not hasattr(itertools, "batched"):
        itertools.batched = _batched
    for p in (PYCGFX, os.path.join(HERE, "shims")):
        if p not in sys.path:
            sys.path.insert(0, p)
    spec = importlib.util.spec_from_file_location("pycgfx_main", os.path.join(PYCGFX, "main.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    import cgfx.mtob
    cgfx.mtob.hash = hash64
    return module


def convert(gltf_path):
    """The CGFX's bytes for the glTF scene at gltf_path."""
    pycgfx = load_pycgfx()
    import gltflib
    from cgfx.canm import (FloatAnimationCurve, FloatSegment, InterpolationType, QuantizationType,
                           RepeatMethod, StepLinear64Key)
    from cgfx.mtob import ConstantColorSource, MTOBFlag
    from cgfx.sobj import BillboardMode

    gltf = gltflib.GLTF.load(gltf_path, load_file_resources=True)
    scene = pycgfx.convert_gltf(gltf)
    cmdl = scene.data.models["COMMON"]
    bones = cmdl.skeleton.bones

    # 1. (each of our meshes is used by one node, named like it)
    mesh_node = {gltf.model.meshes[n.mesh].name: n.name for n in gltf.model.nodes if n.mesh is not None}
    for sobj_mesh in cmdl.meshes.data.contents:
        name = max((m for m in mesh_node if sobj_mesh.name.startswith(m)), key=len)
        sobj_mesh.mesh_node_name = bones[mesh_node[name]]
    # 2.
    bones.dict.regenerate()
    # 9.
    for name in BILLBOARDS:
        bones[name].billboard_mode = BillboardMode.World
    # 3. and 4.
    blend = {m.name for m in (gltf.model.materials or []) if m.alphaMode == "BLEND"}
    for name in cmdl.materials:
        material = cmdl.materials[name]
        if name in blend:
            material.transluscency_kind = 1
        material.flags = MTOBFlag(0)
        stage = material.fragment_shader.texture_combiners[0]
        stage.constant = ConstantColorSource.Diffuse
        stage.src_rgb = stage.src_alpha = 0x0E3        # texture 0 x the constant (the material's colour)
        stage.combine_rgb = stage.combine_alpha = 1    # modulate
        for stage in material.fragment_shader.texture_combiners[1:]:
            stage.src_rgb = stage.src_alpha = 0x00F    # the previous stage, unchanged
            stage.combine_rgb = stage.combine_alpha = 0
    if list(scene.data.material_animations):
        raise ValueError("material animations aren't safe in a HOME Menu banner")
    for name in scene.data.skeletal_animations:
        animation = scene.data.skeletal_animations[name]
        frames = float(animation.frame_size)
        # 5.
        animation.looping = True
        for member in animation.member_animations_data:
            bone = animation.member_animations_data[member]
            for curve in vars(bone).values():
                if hasattr(curve, "segments") and curve.segments:
                    curve.start_frame = min(sg.start_frame for sg in curve.segments)
                    curve.end_frame = max(sg.end_frame for sg in curve.segments)
                    curve.pre_repeat_method = curve.post_repeat_method = RepeatMethod.Repeat

        def linear_turn(bone, radians, start=0.0):
            bone.rot_x = bone.rot_z = None
            bone.scale_x = bone.scale_y = bone.scale_z = None
            bone.pos_x = bone.pos_y = bone.pos_z = None
            curve, seg = FloatAnimationCurve(), FloatSegment()
            curve.start_frame, curve.end_frame = 0.0, frames
            curve.pre_repeat_method = curve.post_repeat_method = RepeatMethod.Repeat
            seg.start_frame, seg.end_frame = 0.0, frames
            seg.interpolation, seg.quantization = InterpolationType.Linear, QuantizationType.StepLinear64
            seg.keys = [StepLinear64Key(0.0, start), StepLinear64Key(frames, start + radians)]
            curve.segments.append(seg)
            bone.rot_y = curve

        # 6.
        turns = frames / (10.0 * FRAMES_PER_SECOND)
        if abs(turns - round(turns)) > 1e-3 or "autorotate" not in animation.member_animations_data:
            raise ValueError("the animation must be whole 10 s turns, with an autorotate member")
        linear_turn(animation.member_animations_data["autorotate"], 2 * math.pi * round(turns))
        # 7.
        for member in animation.member_animations_data:
            if member.endswith("_spin"):
                linear_turn(animation.member_animations_data[member], -2 * math.pi, SPIN_START)
    raw = pycgfx.write(scene)
    if len(raw) > CGFX_LIMIT:
        raise ValueError(f"the banner's CGFX is {len(raw)} bytes, over the HOME Menu's {CGFX_LIMIT}")
    return raw
