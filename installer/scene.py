"""The installer's film: the Yuppi figure, a ball of yarn, and the logo they turn into.

blender -b -P installer/scene.py -- OUT_DIR [first last [step]]   writes OUT_DIR/00000.png ...
installer/film.cmd turns the pictures into film.mp4.
"""
import math, sys
import bpy
import numpy as np

FPS = 60
INTRO, IDLE, BUILD, DONE, SAD, BYE = 0, 150, 390, 690, 930, 1110  # first frame of each part
END = 1224
TAU = 2 * math.pi
UP = np.array([0., 0, 1])


def smooth(x, a=0., b=1.):
    x = np.clip((np.asarray(x, float) - a) / (b - a), 0, 1)
    return x * x * x * (x * (6 * x - 15) + 10)


def lerp(a, b, k): return np.asarray(a, float) * (1 - k) + np.asarray(b, float) * k


def spring(t, freq=2.6, damp=5.):
    """0 at t<=0, overshoots, settles at 1."""
    return 0. if t <= 0 else 1 - math.exp(-damp * t) * math.cos(TAU * freq * t)


def wobble(t, freq=3., damp=5.):
    """A hit at t=0 that rings out."""
    return 0. if t <= 0 else math.exp(-damp * t) * math.sin(TAU * freq * t)


# ------------------------------------------------------------------ the thread

L, R = 140., .2                 # length and radius of the thread
BALL = np.array([2.35, -.5, 1.72])
N = 2400
M = np.linspace(0, L, N)        # where along the thread; 0 is the core of the ball
HALF, BACK, MID = 3.75, 1.05, 3.8  # the tile: half its size, how far behind the figure, height of its centre


def resample(p, step=.05):
    d = np.r_[0, np.cumsum(np.linalg.norm(np.diff(p, axis=0), axis=1))]
    s = np.arange(0, d[-1], step)
    return np.stack([np.interp(s, d, p[:, i]) for i in range(3)], 1), d[-1]


def make_ball():
    r = 1.52 * (M / L * .985 + .015) ** (1 / 3)
    a = np.cumsum(np.gradient(M) / r)
    q, w = a * .131, a * .0837
    ax = np.stack([np.sin(q) * np.cos(w), np.sin(q) * np.sin(w), np.cos(q)], 1)
    u = np.cross(ax, np.array([.31, .77, .55])); u /= np.linalg.norm(u, axis=1)[:, None]
    v = np.cross(ax, u)
    return (u * np.cos(a)[:, None] + v * np.sin(a)[:, None]) * r[:, None]


def rounded_square(u, half):
    """Point at share u of the way around the icon's outline, from the middle of the bottom edge."""
    r = np.maximum(1.75 - (HALF - half), .25 * half)
    e = half - r
    arc = math.pi / 2 * r
    side = 2 * e + arc
    s = (u % 1) * 4 * side + e + arc / 2 + e - e - arc / 2   # 0 = middle of the bottom edge
    k, t = np.floor(s / side), s % side
    a = np.clip(t - 2 * e, 0, None) / r
    x = np.minimum(t, 2 * e) - e + r * np.sin(a)
    y = -half + r * (1 - np.cos(a))
    c, n = np.cos(k * math.pi / 2), np.sin(k * math.pi / 2)
    return x * c - y * n, x * n + y * c


def make_way():
    """From the ball, twice around the figure, then into the tile from its edge to its middle."""
    t = np.linspace(0, 1, 900)
    a = -.35 + t * TAU * 2.6
    rad = np.interp(t, [0, .25, .8, 1], [2.6, 3.1, 3.4, 4.2])
    helix = np.stack([np.cos(a) * rad, -np.sin(a) * rad * .8, 2.7 - 1.25 * np.sin(a) * smooth(t, 0, .2) - .9 * (1 - smooth(t, 0, .25))], 1)
    gap = 1.93 * R
    b = np.linspace(0, (HALF - R) / gap - .15, 12000)
    step = np.floor(b) + smooth(b % 1, .93, 1)      # rings, each stepping inwards behind the figure's leg
    x, z = rounded_square(b, HALF - R - step * gap)
    tile = np.stack([x, np.full_like(x, BACK), z + MID], 1)
    k = smooth(np.linspace(0, 1, 260))[:, None]
    p0, p1, d0, d1 = helix[-1], tile[0], helix[-1] - helix[-2], tile[1] - tile[0]
    d0, d1 = d0 / np.linalg.norm(d0) * 9, d1 / np.linalg.norm(d1) * 9
    u = np.linspace(0, 1, 260)[:, None]
    join = (2*u**3-3*u**2+1)*p0 + (u**3-2*u**2+u)*d0 + (3*u**2-2*u**3)*p1 + (u**3-u**2)*d1
    lead, n0 = resample(np.r_[helix, join[1:-1]])
    coil, n1 = resample(tile)
    return np.r_[lead, coil], n0, n1


def make_arrival():
    """The way in, from the ball outwards to far off the left edge."""
    t = np.linspace(0, 1, 4000)
    x = BALL[0] - t * 180
    return resample(np.stack([x, BALL[1] + 2.6 * smooth(t, 0, .016) + .5 * np.sin(t * 60), BALL[2] + .9 + 1.15 * np.sin(t * 52 + .4)], 1))[0]


COIL_LEN = 0
B = make_ball()
WAY, LEAD, COIL_LEN = make_way()
IN = make_arrival()


def along(p, s):
    s = np.clip(s / .05, 0, len(p) - 1.001)
    i = s.astype(int)
    return p[i] + (p[i + 1] - p[i]) * (s - i)[:, None]


def icon_color(x, y):
    """The gradient of assets/make_icon.py; x, y in 0..1 from the top left."""
    spots = [(.1, .05, .28, (255, 190, 60)), (.9, .1, .3, (255, 95, 40)), (.95, .75, .3, (225, 30, 170)),
             (.2, .95, .32, (95, 40, 235)), (.05, .5, .22, (255, 90, 120))]
    x, y = x + .07 * np.sin(6 * y + 1.3), y + .07 * np.sin(5 * x + .4)
    tot, col = np.full_like(x, .35), np.stack([np.full_like(x, .35 * v) for v in (240, 60, 90)], 1)
    for sx, sy, r, c in spots:
        w = 2.2 * np.exp(-((x - sx) ** 2 + (y - sy) ** 2) / (2 * r * r))
        tot, col = tot + w, col + w[:, None] * np.array(c)
    return (col / tot[:, None] / 255) ** 2.2


YARN = np.array([[255, 179, 71], [255, 106, 53], [255, 70, 80], [238, 47, 134], [177, 58, 196], [120, 66, 240], [177, 58, 196], [238, 47, 134], [255, 90, 60]]) / 255.


def yarn_color(m):
    u = (m / L * 5.3) % 1 * len(YARN)
    i = u.astype(int)
    return (YARN[i % len(YARN)] * (1 - (u - i))[:, None] + YARN[(i + 1) % len(YARN)] * (u - i)[:, None]) ** 2.2


def thread(f):
    """Centre line and colour in frame f, or None."""
    col = yarn_color(M)
    if f < BUILD:
        t = f / FPS
        spin = 0.
        come = M - (L + 9) * float(smooth(t, .05, 1.75) if f < IDLE else 1)
        hit = wobble(t - 1.6, 2.4, 4) if f < IDLE else 0
        breath = 1 + .012 * math.sin(TAU * (f - IDLE) / 120) if f >= IDLE else 1 + .1 * hit
        ball = B * np.array([1 / math.sqrt(breath), 1 / math.sqrt(breath), breath]) + BALL
        k = smooth(come / 5)[:, None]
        p = ball * (1 - k) + along(IN, np.maximum(come, 0)) * k
        return p, col
    if f < SAD:
        t = (f - BUILD) / FPS
        total = LEAD + COIL_LEN
        go = (total + 0.) * float(smooth(t, .12, 3.3) if f < DONE else 1)
        d = go - (L - M) * (COIL_LEN / L)
        k = smooth(d / 4)[:, None]
        shake = np.array([.05 * math.sin(t * 40), 0, .04 * math.sin(t * 53)]) * float(smooth(t, 0, .2) * (1 - smooth(t, 1.6, 2.2)))
        p = (B + BALL + shake) * (1 - k) + along(WAY, np.maximum(d, 0)) * k
        q = icon_color(p[:, 0] / (2 * HALF) + .5, .5 - (p[:, 2] - MID) / (2 * HALF))
        c = smooth((d - LEAD + 6) / 8)[:, None]
        return p, col * (1 - c) + q * c
    return None


SIDES = 12


def tube(p):
    t = np.gradient(p, axis=0)
    t /= np.maximum(np.linalg.norm(t, axis=1), 1e-9)[:, None]
    u = np.zeros_like(p)
    n = np.cross(t[0], [.3, .2, .9]); n /= np.linalg.norm(n)
    for i in range(len(p)):
        n = n - t[i] * n.dot(t[i]); n /= max(np.linalg.norm(n), 1e-9); u[i] = n
    v = np.cross(t, u)
    a = np.arange(SIDES) * TAU / SIDES
    x = np.clip(np.minimum(np.arange(len(p)), np.arange(len(p))[::-1]) * (L / N) / R, .01, 1)
    r = R * np.sqrt(1 - (1 - x) ** 2)
    ring = p[:, None] + (u[:, None] * np.cos(a)[None, :, None] + v[:, None] * np.sin(a)[None, :, None]) * r[:, None, None]
    return ring.reshape(-1, 3)


# ------------------------------------------------------------------ the figure

def bez(a, b, c, r0, r1, n=26):
    t = np.linspace(0, 1, n)[:, None]
    p = (1 - t) ** 2 * np.array(a) + 2 * t * (1 - t) * np.array(b) + t * t * np.array(c)
    return np.c_[p, r0 + (r1 - r0) * t]


# (x, y, z) above the sole of the foot, measured from the logo
CHEER = dict(l=((-2.06, 0, 2.6), (-2.19, 0, 4.6)), r=((2.06, 0, 2.78), (2.12, 0, 5.1)), head=(0, 0, 4.53), foot=-.2)
CALM = dict(l=((-1.55, -.1, 2.75), (-1.62, -.35, 1.35)), r=((1.5, -.1, 2.75), (1.55, -.35, 1.35)), head=(0, -.05, 4.2), foot=0)
DROOP = dict(l=((-1.3, -.25, 2.6), (-1.25, -.55, 1.05)), r=((1.25, -.25, 2.6), (1.2, -.55, 1.05)), head=(0, -.5, 3.95), foot=0)
WAVE = dict(CALM, r=((1.9, -.1, 2.5), (2.3, -.2, 4.7)))


def mix(a, b, k):
    return dict(l=tuple(lerp(p, q, k) for p, q in zip(a['l'], b['l'])), r=tuple(lerp(p, q, k) for p, q in zip(a['r'], b['r'])),
                head=lerp(a['head'], b['head'], k), foot=a['foot'] * (1 - k) + b['foot'] * k)


def limbs(p):
    base = (-.06, 0, 2.22)
    return np.r_[bez(base, p['l'][0], p['l'][1], .75, .66), bez(base, p['r'][0], p['r'][1], .75, .69),
                 bez((-.06, 0, 2.3), (-.03, 0, 1.5), (p['foot'], 0, .66), .8, .66)]


def blink(t, *at):
    return 1 - .92 * max([math.exp(-((t - a) / .045) ** 2) for a in at] + [0])


def act(f):
    """Pose, place, squash (1 = none), tilt, head turn (yaw, pitch, roll), eye height; None = off stage."""
    if f < IDLE:
        t = f / FPS
        if t < .95: return None
        fall = min((t - .95) / .42, 1)
        z = 9.5 * (1 - fall * fall)
        land = t - 1.37
        sq = 1 + .1 * (fall < 1) * fall - .3 * wobble(land, 2.1, 6.)
        arms = mix(CALM, CHEER, .02 + .73 * (1 - float(smooth(land, 0, .4))))
        look = float(smooth(land, .3, .7))
        return dict(pose=arms, at=(-1.75, 0, z), sq=sq, tilt=0, head=(.55 * look, -.1 * look, 0), eye=blink(land, .06))
    if f < BUILD:
        t = (f - IDLE) / FPS
        w = math.sin(TAU * t / 2)
        cam = float(smooth(t, .9, 1.25) - smooth(t, 2.9, 3.3))
        p = mix(CALM, CHEER, .02 + .02 * w)
        return dict(pose=p, at=(-1.75, 0, 0), sq=1 + .014 * w, tilt=.025 * math.sin(TAU * t / 4), head=(.55 - .5 * cam, -.1 + .08 * cam, .1 * cam), eye=blink(t, 1.05, 2.3, 2.5))
    if f < DONE:
        t = (f - BUILD) / FPS
        slide = float(smooth(t, .5, 1.5))
        hop = max(0., math.sin(math.pi * np.clip((t - .5) / .5, 0, 1))) * .5 + max(0., math.sin(math.pi * np.clip((t - 1.0) / .5, 0, 1))) * .4
        crouch = float(smooth(t, 2.35, 2.85) * (1 - smooth(t, 2.85, 2.98)))
        up = float(smooth(t, 2.85, 3.12))
        J, T0, T1 = 2.3, 2.88, 3.62                      # the jump
        u = np.clip((t - T0) / (T1 - T0), 0, 1)
        z = hop + 4 * J * u * (1 - u) + .59 * float(smooth(u, .5, 1))
        look = 1 - float(smooth(t, 2.3, 2.7))
        yaw = look * (.55 * (1 - slide) + .75 * math.sin(max(0, t - .7) * 4.2) * slide)
        land = wobble(t - T1, 2.2, 4.5)
        p = mix(mix(CALM, DROOP, .5 * crouch), CHEER, up * (1 - 0) + .10 * land)
        p = mix(p, CHEER, .25 * float(smooth(t, .3, .8) * (1 - smooth(t, 2.2, 2.6))))
        return dict(pose=p, at=(-1.75 * (1 - slide), 0, z), sq=1 - .24 * crouch + .16 * math.sin(math.pi * u) * (u < .7) - .13 * land,
                    tilt=.10 * float(smooth(t, 2.9, 3.5)), head=(yaw, -.12 * look - .1 * crouch, 0), eye=blink(t, .1, 1.5, 2.6, 3.68))
    if f < SAD:
        t = (f - DONE) / FPS
        w = math.sin(TAU * t / 2)
        p = mix(CHEER, CALM, .05 * (1 - math.cos(TAU * t)) * .5)
        n = float(smooth(t, 1.2, 1.5) - smooth(t, 2.1, 2.4))
        return dict(pose=p, at=(0, 0, .59 + .06 * w), sq=1 + .012 * math.sin(TAU * t / 2), tilt=.10, head=(.0, .05 * math.sin(TAU * t), .16 * n), eye=blink(t, .7, 2.6))
    if f < BYE:
        t = (f - SAD) / FPS
        w = math.sin(TAU * t / 3)
        look = float(smooth(t, 1.1, 1.5) - smooth(t, 2.3, 2.7))
        return dict(pose=mix(DROOP, CALM, .1 + .1 * w), at=(0, 0, 0), sq=.97 + .012 * w, tilt=.02 * w, head=(.12 * (1 - look), -.42 * (1 - look) + .08 * look, .14 * look), eye=.72 * blink(t, 1.05, 2.0, 2.35))
    t = (f - BYE) / FPS
    hi = float(smooth(t, 0, .25) - smooth(t, 1.0, 1.2))
    p = mix(mix(DROOP, CALM, .1 + .9 * float(smooth(t, 0, .25))), WAVE, hi)
    swing = .55 * math.sin(TAU * t * 2.6) * hi
    p['r'] = (p['r'][0], np.array(p['r'][1]) + np.array([swing, 0, -.25 * abs(swing)]))
    crouch = float(smooth(t, 1.05, 1.28) * (1 - smooth(t, 1.28, 1.36)))
    u = max(0, t - 1.3)
    p = mix(p, CHEER, float(smooth(u, 0, .2)))
    return dict(pose=p, at=(0, 0, 26 * u * u + 8 * u), sq=.97 + .03 * min(t * 4, 1) - .25 * crouch + .2 * float(smooth(u, 0, .15)), tilt=0,
                head=(.0, -.42 * (1 - float(smooth(t, 0, .2))), .12 * hi), eye=.72 + .28 * min(t * 5, 1))


# ------------------------------------------------------------------ Blender

def material(name, color, rough, coat=0., sss=0., attr=None):
    m = bpy.data.materials.new(name); m.use_nodes = True
    s = m.node_tree.nodes['Principled BSDF']
    s.inputs['Base Color'].default_value = (*color, 1)
    s.inputs['Roughness'].default_value = rough
    s.inputs['Coat Weight'].default_value = coat
    s.inputs['Coat Roughness'].default_value = .2
    s.inputs['Subsurface Weight'].default_value = sss
    s.inputs['Subsurface Radius'].default_value = (.5, .3, .3)
    s.inputs['Subsurface Scale'].default_value = .4
    if attr:
        a = m.node_tree.nodes.new('ShaderNodeAttribute'); a.attribute_name = attr
        m.node_tree.links.new(a.outputs['Color'], s.inputs['Base Color'])
    return m


def obj(name, verts, faces, mat):
    me = bpy.data.meshes.new(name); me.from_pydata(verts.tolist(), [], faces.tolist()); me.materials.append(mat)
    me.shade_smooth()
    o = bpy.data.objects.new(name, me); bpy.context.collection.objects.link(o)
    return o


def put(o, verts):
    o.data.vertices.foreach_set('co', verts.astype(np.float32).ravel()); o.data.update()


def ball_mesh(n=20, k=14):
    th, ph = np.linspace(0, math.pi, k + 1), np.arange(n) * TAU / n
    v = np.array([[math.sin(a) * math.cos(b), math.sin(a) * math.sin(b), math.cos(a)] for a in th for b in ph])
    f = np.array([[i * n + j, (i + 1) * n + j, (i + 1) * n + (j + 1) % n, i * n + (j + 1) % n] for i in range(k) for j in range(n)])
    return v, f


def light(name, at, to, size, power, color):
    d = bpy.data.lights.new(name, 'AREA'); d.size = size; d.energy = power; d.color = color
    o = bpy.data.objects.new(name, d); bpy.context.collection.objects.link(o)
    aim(o, at, to)
    return o


def aim(o, at, to):
    import mathutils
    o.location = at
    o.rotation_euler = (mathutils.Vector(to) - mathutils.Vector(at)).to_track_quat('-Z', 'Y').to_euler()


SV, SF = ball_mesh()


class Stage:
    def __init__(s, samples):
        bpy.ops.wm.read_factory_settings(use_empty=True)
        sc = bpy.context.scene
        sc.render.engine = 'CYCLES'
        pref = bpy.context.preferences.addons['cycles'].preferences
        for kind in ('OPTIX', 'HIP', 'ONEAPI', 'CUDA'):
            try: pref.compute_device_type = kind
            except TypeError: continue
            pref.get_devices()
            gpus = [d for d in pref.devices if d.type == kind]
            if gpus:
                for d in pref.devices: d.use = d.type == kind
                sc.cycles.device = 'GPU'; print('GPU', kind, [d.name for d in gpus]); break
        sc.cycles.samples = samples
        sc.cycles.use_adaptive_sampling = True; sc.cycles.adaptive_threshold = .04
        sc.cycles.use_denoising = True; sc.cycles.denoising_use_gpu = True; sc.cycles.denoising_quality = 'FAST'; sc.cycles.denoising_prefilter = 'NONE'
        sc.cycles.max_bounces = 4; sc.cycles.caustics_reflective = sc.cycles.caustics_refractive = False
        sc.render.use_persistent_data = True
        sc.render.resolution_x, sc.render.resolution_y = 1440, 880
        sc.render.image_settings.file_format = 'PNG'; sc.render.image_settings.compression = 15; sc.render.image_settings.color_mode = 'RGB'
        sc.view_settings.view_transform = 'Standard'
        w = bpy.data.worlds.new('w'); sc.world = w; w.use_nodes = True
        w.node_tree.nodes['Background'].inputs[0].default_value = (.0030, .0030, .0034, 1)  # #0a0a0b
        cam = bpy.data.cameras.new('c'); cam.lens = 62; s.cam = bpy.data.objects.new('c', cam)
        bpy.context.collection.objects.link(s.cam); sc.camera = s.cam
        aim(s.cam, (0, -27, 5.4), (0, 0, 3.75))
        light('key', (-7, -10, 13), (0, 0, 3), 7, 2150, (1, .93, .86))
        light('fill', (9, -11, 5), (0, 0, 3), 8, 700, (1, .72, .84))
        rims = [light('rim l', (-9, 7, 8), (0, 0, 3), 4, 1500, (.55, .35, 1)), light('rim r', (9, 7, 9), (0, 0, 3), 4, 1500, (1, .42, .3))]
        floor = obj('floor', np.array([[-60, -40, 0], [60, -40, 0], [60, 60, 0], [-60, 60, 0.]]), np.array([[0, 1, 2, 3]]), material('floor', (0, 0, 0), .34))
        s.fade_floor(floor.data.materials[0])
        rest = bpy.data.collections.new('not the floor')
        for r in rims: r.light_linking.receiver_collection = rest
        i = np.arange(N - 1)[:, None] * SIDES; j = np.arange(SIDES)[None]
        f = np.stack([i + j, i + (j + 1) % SIDES, i + SIDES + (j + 1) % SIDES, i + SIDES + j], -1).reshape(-1, 4)
        s.yarn = obj('yarn', np.zeros((N * SIDES, 3)), f, material('yarn', (1, .3, .1), .42, .25, 0, 'c'))
        s.col = s.yarn.data.color_attributes.new('c', 'FLOAT_COLOR', 'POINT')
        # a darker plate that closes the gaps between the rings
        ro = np.stack(rounded_square(np.arange(160) / 160, HALF - .3), 1)
        v = np.concatenate([np.c_[ro[:, 0] * k, np.zeros(160), ro[:, 1] * k] for k in np.linspace(1, 1e-4, 24)])
        i = np.arange(23)[:, None] * 160; j = np.arange(160)[None]
        s.plate = obj('plate', v, np.stack([i + j, i + (j + 1) % 160, i + 160 + (j + 1) % 160, i + 160 + j], -1).reshape(-1, 4), material('plate', (1, 0, 0), .6, 0, 0, 'c'))
        c = icon_color(v[:, 0] / (2 * HALF) + .5, .5 - v[:, 2] / (2 * HALF)) * .55
        s.plate.data.color_attributes.new('c', 'FLOAT_COLOR', 'POINT').data.foreach_set('color', np.c_[c, np.ones(len(c))].astype(np.float32).ravel())
        rest.objects.link(s.plate)
        white = material('white', (.88, .85, .84), .38, .35)
        n = len(limbs(CALM))
        s.body = obj('body', np.zeros((n * len(SV), 3)), np.concatenate([SF + k * len(SV) for k in range(n)]), white)
        r = s.body.modifiers.new('melt', 'REMESH'); r.mode = 'VOXEL'; r.voxel_size = .075; r.use_smooth_shade = True
        g = s.body.modifiers.new('soft', 'SMOOTH'); g.factor = .5; g.iterations = 14
        bv, bf = ball_mesh(64, 40)
        s.head = obj('head', bv * 1.03, bf, white)
        eye = material('eye', (.10, .006, .07), .25, .6)
        s.eyes = [obj('eye', np.c_[bv[:, :2] * (np.maximum(1 - np.abs(bv[:, 2:]) ** 3.2, 0) ** .5 / np.maximum(np.linalg.norm(bv[:, :2], axis=1), 1e-6)[:, None]), bv[:, 2]], bf, eye) for _ in range(2)]
        for e in s.eyes: e.parent = s.head
        for o in (s.yarn, s.body, s.head, *s.eyes): rest.objects.link(o)
        rng = np.random.default_rng(4)
        s.bits = []
        for k in range(46):
            a, sp = rng.uniform(0, TAU), rng.uniform(.6, 1)
            t = np.linspace(-1, 1, 24)
            arc = np.stack([t * .3, np.zeros(24), .12 * np.cos(t * rng.uniform(1, 3))], 1)
            v = np.concatenate([SV * .075 + q for q in arc])
            c = icon_color(np.array([rng.uniform()]), np.array([rng.uniform()]))[0]
            o = obj('bit', v, np.concatenate([SF + i * len(SV) for i in range(24)]), material('bit', tuple(c), .45))
            rest.objects.link(o)
            s.bits.append((o, np.array([math.cos(a) * 3.3, 1.5, 3.8 + 3.3 * math.sin(a)]), np.array([math.cos(a) * 6 * sp, rng.uniform(-3, .5), 8 + 5 * sp * math.sin(a)]), rng.uniform(-9, 9, 3), rng.uniform(0, 6, 3)))

    @staticmethod
    def fade_floor(m):
        """Lit near the middle, exactly the background further out, so no horizon shows."""
        t = m.node_tree; b = t.nodes['Principled BSDF']; new = t.nodes.new
        geo, ln, mr, ramp = new('ShaderNodeNewGeometry'), new('ShaderNodeVectorMath'), new('ShaderNodeMapRange'), new('ShaderNodeMix')
        ln.operation = 'LENGTH'; ramp.data_type = 'RGBA'; mr.interpolation_type = 'SMOOTHERSTEP'
        mr.inputs['From Min'].default_value = 2.; mr.inputs['From Max'].default_value = 8.5
        t.links.new(geo.outputs['Position'], ln.inputs[0]); t.links.new(ln.outputs['Value'], mr.inputs['Value'])
        bg = new('ShaderNodeEmission'); bg.inputs[0].default_value = (.0030, .0030, .0034, 1)
        b.inputs['Base Color'].default_value = (.006, .0055, .007, 1)
        x = new('ShaderNodeMixShader')
        t.links.new(mr.outputs['Result'], x.inputs[0]); t.links.new(b.outputs[0], x.inputs[1]); t.links.new(bg.outputs[0], x.inputs[2])
        t.links.new(x.outputs[0], t.nodes['Material Output'].inputs['Surface'])

    def pose(s, f):
        from mathutils import Matrix, Euler, Vector
        # the finished logo sways as one piece
        sway = 0.
        if DONE <= f < SAD: sway = .13 * math.sin(TAU * (f - DONE) / FPS / 4)
        pop = 1.
        if BUILD <= f < DONE: pop = 1 + .05 * wobble((f - BUILD) / FPS - 3.62, 2.4, 5)
        whole = Matrix.Translation((0, .4, 0)) @ Matrix.Rotation(sway, 4, 'Z') @ Matrix.Diagonal((pop, pop, 2 - pop, 1)) @ Matrix.Translation((0, -.4, 0))
        t = (f - BUILD) / FPS
        far = float(smooth(t, .3, 2.6)) if f < SAD else 0.
        side = .35 * (1 - far) if f < SAD else 0.
        aim(s.cam, lerp((side, -21.5, 4.3), (0, -26.5, 5.), far), lerp((side, 0, 2.75), (0, 0, 3.7), far))
        th = thread(f)
        s.yarn.hide_render = th is None
        if th:
            put(s.yarn, tube(th[0]))
            s.col.data.foreach_set('color', np.repeat(np.c_[th[1], np.ones(N)], SIDES, 0).astype(np.float32).ravel())
        s.yarn.matrix_world = whole
        grow = float(smooth(t, 2.35, 3.0)) if f < SAD else 0.
        s.plate.hide_render = grow <= 0
        s.plate.matrix_world = whole @ Matrix.Translation((0, BACK + .06, MID)) @ Matrix.Scale(max(grow, .001), 4)
        a = act(f)
        for o in (s.body, s.head, *s.eyes): o.hide_render = a is None
        if a:
            q = limbs(a['pose'])
            put(s.body, np.concatenate([SV * r + (x, y, z) for x, y, z, r in q]))
            k = a['sq']; w = 1 / math.sqrt(k)
            m = whole @ Matrix.Translation(a['at']) @ Matrix.Rotation(a['tilt'], 4, 'Y') @ Matrix.Diagonal((w, w, k, 1))
            s.body.matrix_world = m
            yaw, pitch, roll = a['head']
            h = m @ Matrix.Translation(Vector(a['pose']['head'])) @ Euler((-pitch, roll, yaw)).to_matrix().to_4x4()
            s.head.matrix_world = h
            for e, x in zip(s.eyes, (-.31, .33)):
                e.matrix_parent_inverse = Matrix()
                e.matrix_local = Matrix.Translation((x, -.95, .02)) @ Matrix.Rotation(x * 1.0, 4, 'Z') @ Matrix.Diagonal((.155, .1, .33 * a['eye'], 1))
        t -= 3.1
        for o, start, v, spin, rot in s.bits:
            p = start + v * t + np.array([0, 0, -10.]) * t * t
            o.hide_render = not (BUILD <= f < DONE and t > 0 and p[2] > .05)
            o.location = p; o.rotation_euler = rot + spin * t


def main():
    a = sys.argv[sys.argv.index('--') + 1:]
    out = a[0]
    todo = range(int(a[1]), int(a[2]), int(a[3]) if len(a) > 3 else 1) if len(a) > 2 else range(END)
    import os
    st = Stage(int(os.environ.get('SAMPLES', 48)))
    sc = bpy.context.scene
    sc.render.resolution_percentage = int(os.environ.get('PERCENT', 100))
    for f in todo:
        path = f'{out}/{f:05d}.png'
        if os.path.exists(path): continue
        st.pose(f)
        sc.render.filepath = path
        bpy.ops.render.render(write_still=True)


main()
