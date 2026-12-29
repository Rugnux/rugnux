#!/usr/bin/env python3
"""Rugnux logo: emblem, small-size icon, one-colour mark, wordmark and lockups.

    python3 gen.py [OUTDIR] [--no-render]

Python standard library only, no input files. Writes the six SVG files next to itself (or into OUTDIR) and,
on macOS (qlmanage + sips), the PNG previews in preview/.

All emblem coordinates are in a 512 box. The foreground viaduct is the module of the wordmark's 'n'
(deck top 380, crown 408.47, springline 446, pitch 103.53, opening 75.06, pier 28.47) and must not move.
Its piers stand on a snow bench at y = 480; the eye level of the valley floor is y = 452. Road and stream
are ribbons on that floor: a point at depth factor k (1 at the viaduct, larger = nearer) and h below the
eye is drawn at y = 452 + h k. The stream lies in a bed river_drop below the bench (6.5 px = 1 m).
"""
import math, os, shutil, subprocess, sys, tempfile

NIGHT, GAP, HALO, MOON = "#0c1445", "#1a2470", "#6343ff", "#cdd3e3"
SNOW, SHADE, FOREST, DEEP, BLACK = "#f4f2ff", "#9d8ff5", "#1b1878", "#141158", "#05071c"
STONE, RED, GOLD, GLINT = "#efe3c8", "#e0242f", "#ffd866", "#d8d1ff"
PAGE_DARK = "#0f1324"

# reciprocal lattice of the sky: origin (the direct beam = the moon) at 390,118
STARS = [(30,54,2.2), (22,99,2.2), (14,144,2.1), (75,62,2.4), (67,107,1.9), (59,152,2.5), (51,197,2.3), (43,242,2.2), (35,287,1.9), (120,70,2.5), (112,115,2.5), (88,250,2.5), (80,295,2.1), (173,33,2.9), (165,78,3), (157,123,3.2), (149,168,3.4), (133,258,2.1), (125,303,1.8), (218,41,3), (210,86,2.8), (202,131,3.1), (194,176,3.9), (186,221,2.6), (178,266,3.2), (170,311,3), (263,49,3.7), (255,94,3.6), (247,139,4.8), (239,184,3.8), (231,229,4), (223,274,2.5), (215,319,2.2), (316,12,3.6), (308,57,3.9), (300,102,4.1), (292,147,5.2), (284,192,5), (276,237,4.1), (268,282,3.7), (260,327,3.4), (361,20,4.6), (329,200,5.4), (321,245,4), (313,290,2.8), (406,28,5.7), (366,253,4.3), (358,298,2.9), (451,36,3.8), (419,216,4.6), (411,261,3.7), (403,306,3.4), (496,44,3.4), (488,89,4), (480,134,5.5), (472,179,5.3), (464,224,4.8), (456,269,4.2), (448,314,2.7), (501,277,3.4), (493,322,2.9)]

def n(v):
    s = "%.1f" % v
    return s[:-2] if s.endswith(".0") else s

def pts(p):
    return "L".join("%s %s" % (n(x), n(y)) for x, y in p)

def poly(p):
    return "M" + pts(p) + "Z"

def path(d, fill, extra=""):
    return '<path d="%s" fill="%s"%s/>' % (d, fill, (" " + extra) if extra else "")

def inside(p, pg):
    x, y = p; c = False
    for i in range(len(pg)):
        (x1, y1), (x2, y2) = pg[i], pg[(i + 1) % len(pg)]
        if (y1 > y) != (y2 > y) and x < x1 + (y - y1) * (x2 - x1) / (y2 - y1):
            c = not c
    return c

def near(p, pg, m):
    for i in range(len(pg)):
        (x1, y1), (x2, y2) = pg[i], pg[(i + 1) % len(pg)]
        dx, dy = x2 - x1, y2 - y1
        t = max(0, min(1, ((p[0] - x1) * dx + (p[1] - y1) * dy) / (dx * dx + dy * dy or 1)))
        if math.hypot(p[0] - x1 - t * dx, p[1] - y1 - t * dy) < m:
            return True
    return False

def interp(p, x):
    for (x1, y1), (x2, y2) in zip(p, p[1:]):
        if x1 <= x <= x2:
            return y1 + (y2 - y1) * (x - x1) / (x2 - x1)
    raise ValueError(x)

def xat(p, y):
    """x of a polyline that runs down the picture, at height y (ends extended)."""
    for (x1, y1), (x2, y2) in zip(p, p[1:]):
        if y <= y2 or (x2, y2) == p[-1]:
            return x1 + (x2 - x1) * (y - y1) / (y2 - y1)

def frange(a, b, m):
    return [a + (b - a) * i / float(m) for i in range(m + 1)]

MX, MY, HR = 390, 118, 58          # moon and halo radius

# ---------------------------------------------------------------- sky
def sky(P):
    land = P["mountain"]
    forest = P["treeline"] + [(530, 420), (-10, 420)]
    tr = [[(x - w / 2, b), (x, b - h), (x + w / 2, b)] for x, b, h, w in P["trees"]]
    vx, hy = P["gap_x"], P["gap_y"]
    hw, mr = P["halo_w"], P["moon_r"]
    out = ['<rect width="512" height="512" fill="%s"/>' % NIGHT]
    if vx or hy:
        out.append('<path d="%s" stroke="%s" stroke-width="5"/>' % ("".join("M%s 0V512" % x for x in vx) + "".join("M0 %sH512" % y for y in hy), GAP))
    out.append('<circle cx="%s" cy="%s" r="%s" fill="none" stroke="%s" stroke-width="%s" opacity="0.6"/>' % (MX, MY, HR, HALO, hw))
    s = []
    for x, y, r in (P["stars"] or STARS):
        p = (x, y)
        if not P["stars"]:
            if inside(p, land) or inside(p, forest) or near(p, land, r + 7) or near(p, forest, r + 7):
                continue
            if any(inside(p, t) or near(p, t, r + 8) for t in tr):
                continue
            if mr + 11 < math.hypot(x - MX, y - MY) < HR + hw:            # no star on the halo ring itself
                continue
            if any(abs(x - g) < r + P["gap_clear"] for g in vx) or any(abs(y - g) < r + P["gap_clear"] for g in hy):
                continue                                                  # a spot in a module gap is not recorded
        s.append('<circle cx="%s" cy="%s" r="%s"/>' % (n(x), n(y), n(r)))
    out.append('<g fill="#fff">' + "".join(s) + "</g>")
    out.append('<circle cx="%s" cy="%s" r="%s" fill="%s"/>' % (MX, MY, mr, MOON))
    return out

def mountain(P):
    M = P["mountain"]
    k = P["summit"]
    return [path(poly(M), SNOW), path(poly(M[:k + 1] + P["ridge"] + [(-10, 420)]), SHADE)]

def conifer(x, base, h, w):
    return "M%s %sL%s %sL%s %sZ" % (n(x - w / 2), n(base), n(x), n(base - h), n(x + w / 2), n(base))

def flank(P):
    out = []
    if P["trees"]:
        out.append(path("".join(conifer(*t) for t in P["trees"]), FOREST))
    out.append(path(poly(P["treeline"] + [(530, 420), (-10, 420)]), FOREST))
    return out

# ---------------------------------------------------------------- upper line: Rugnux viaduct, crag, portal, train
def deck_y(P, x):
    return P["deck"] + (x - 300) * math.tan(math.radians(P["grade"]))

def crag_pts(P):
    """Absolute points; the top ones lie on the treeline, so the rib runs up into the snow of the shoulder."""
    return [(x, interp(P["treeline"], x) if y is None else y) for x, y in P["crag"]]

def crag(P):
    """The pale rock rib the spiral tunnel enters; the forest goes on above it."""
    return [path(poly(crag_pts(P)), SHADE)]

def uv_arches(P):
    x0, pitch, op, b = P["uv_x0"], P["uv_pitch"], P["uv_open"], P["uv_batter"]      # piers widen downwards
    r = op / 2.0
    d = ""
    for i in range(P["uv_k"]):
        a = x0 + (pitch - op) / 2.0 + i * pitch
        ys = deck_y(P, a + r) + P["uv_crown"] + r
        d += "M%s %sL%s %sa%s %s 0 0 1 %s 0L%s %sZ" % (n(a + b), n(ys + 60), n(a), n(ys), n(r), n(r), n(op), n(a + op - b), n(ys + 60))
    return d

def uv_body(P):
    xl, xr = P["uv_x0"] - 8, P["uv_x0"] + P["uv_k"] * P["uv_pitch"] + 4
    return [(xl, deck_y(P, xl)), (xr, deck_y(P, xr)), (xr, deck_y(P, xr) + 70), (xl, deck_y(P, xl) + 70)]

def uv_ground(P):
    return [(x, deck_y(P, x) + dy) for x, dy in P["uv_ground"]]

def upper_viaduct(P):
    g = uv_ground(P)
    return [path(poly(uv_body(P)), STONE), path(uv_arches(P), DEEP), path(poly(g + [(g[-1][0], 400), (g[0][0], 400)]), FOREST)]

def portal_geom(P):
    px = P["portal_x"]; w = P["portal_w"]; y = deck_y(P, px + w / 2.0)
    return px, w, y, P["portal_h"] - P["portal_ry"], P["portal_ry"]

def portal(P):
    """Seen from the side and a little from the front: a narrow arch. The track runs right and away."""
    px, w, y, s, ry = portal_geom(P)
    d = "M%s %sV%sa%s %s 0 0 1 %s 0V%s" % (n(px), n(y - 2), n(y - s), n(w / 2.0), ry, n(w), n(y))
    return [path(d + "Z", BLACK), '<path d="%s" stroke="%s" stroke-width="%s" fill="none"/>' % (d[:d.rindex("V")], STONE, P["portal_ring"])]

def portal_near(P):
    """What is nearer than the train: the rock right of the portal and the near half of the stone ring."""
    px, w, y, s, ry = portal_geom(P)
    x = px + w
    rock = [(x, y - s - ry * 0.55), (x + 26, y - s - ry * 0.55), (x + 26, y + 7), (x, y + 7)]
    return [path(poly(rock), SHADE),
            '<path d="M%s %sa%s %s 0 0 1 %s %sV%s" stroke="%s" stroke-width="%s" fill="none"/>' % (n(px + w / 2.0), n(y - s - ry), n(w / 2.0), ry, n(w / 2.0), ry, n(y + 2), STONE, P["portal_ring"])]

def train_box(P):
    L, gap = P["car_l"], P["car_gap"]
    x_end = P["portal_x"] + P["portal_w"] + P["train_in"]      # the locomotive is already partly in the tunnel
    x0 = x_end - 3 * L - 2 * gap
    cx = x0 + (3 * L + 2 * gap) / 2.0
    return x0, cx, deck_y(P, cx)

def train(P):
    L, H, gap, B = P["car_l"], P["car_h"], P["car_gap"], P["car_band"]
    x0, cx, cy = train_box(P)
    s = ['<g transform="rotate(%s %s %s)">' % (n(P["grade"]), n(cx), n(cy))]
    for i in range(3):
        x = x0 + i * (L + gap)
        s.append('<rect x="%s" y="%s" width="%s" height="%s" rx="%s" fill="%s"/>' % (n(x), n(cy - 3 - H), L, H, n(H * 0.26), RED))
        s.append('<rect x="%s" y="%s" width="%s" height="%s" rx="1.5" fill="%s"/>' % (n(x + 5.8), n(cy - 3 - H + H * 0.26), n(L - 11.6), n(B), GOLD))
    s.append('<rect x="%s" y="%s" width="%s" height="3" fill="%s"/>' % (n(x0 + 2), n(cy - 3), n(3 * L + 2 * gap - 4), BLACK))
    s.append("</g>")
    return ["".join(s)]

# ---------------------------------------------------------------- foreground: valley floor, road, stream, viaduct I
PITCH, OPEN, RAD, SPRING, DECK = 103.5294, 75.0588, 37.5294, 446, 380
X0 = 11.4118
FEET = 480.0
HORIZON = 452.0          # eye level: the viewer stands on the bench, about 11 m under the deck

def gy(k):
    """Picture height of the bench at depth factor k (k = 1 at the viaduct, larger = nearer)."""
    return HORIZON + (FEET - HORIZON) * k

def road_c(P, k):
    if k >= 1:
        return P["road_x"] + P["road_near"] * ((k - 1) / 0.9) ** P["road_pow"]
    return P["road_x"] + P["road_far"] * ((1 - k) / 0.5) ** 2

def river_c(P, k):
    """The stream runs towards the viewer and a little to the right: the eye is river_eye left of its axis."""
    c = P["river_x"] + P["river_eye"] * (k - 1)
    if k < 1:
        c += P["river_far"] * ((1 - k) / 0.5) ** 2
    return c

def ribbon(cf, hw, ks, yf, wob=None):
    L, R = [], []
    for k in ks:
        # banks of a stream are not parallel: a slow wobble, different on each side
        wl, wr = (wob * math.sin(9.0 * k + 0.6), wob * 0.8 * math.sin(11.0 * k + 2.4)) if wob else (0, 0)
        L.append((cf(k) - (hw + wl) * k, yf(k))); R.append((cf(k) + (hw + wr) * k, yf(k)))
    return L, R

def road(P, k0, k1, m):
    """Packed-snow track of constant real width on the bench: smooth parallel edges, two runner tracks."""
    ks = frange(k0, k1, m)
    L, R = ribbon(lambda k: road_c(P, k), P["road_hw"], ks, gy)
    out = [path(poly(L + R[::-1]), P["road_fill"])]
    for u in P["road_ruts"]:
        A = [(road_c(P, k) + (u - P["rut_w"]) * P["road_hw"] * k, gy(k)) for k in ks]
        B = [(road_c(P, k) + (u + P["rut_w"]) * P["road_hw"] * k, gy(k)) for k in ks]
        out.append(path(poly(A + B[::-1]), P["rut_fill"]))
    return out

def trench(P):
    """The Albula in its bed, river_drop below the bench the road and the piers are on. The bed is cut into the
    bench: its two lips are on the bench plane (half width river_hw), the water on the lower plane (half width
    river_w), and what shows between a lip and the water is a bank face. The near lip hides the foot of the near
    bank, so that face is a narrow strip and the far one a broad one.
    Returns the two lip lines, the two water edges and the picture height of the water at depth k."""
    ks = frange(P["river_k0"], 1.0, P["river_mfar"]) + frange(1.0, P["river_k1"], P["river_mnear"])[1:]
    d = P["river_drop"]
    wy = lambda k: HORIZON + (FEET - HORIZON + d) * k
    cf = lambda k: river_c(P, k)
    lipL, lipR = ribbon(cf, P["river_hw"], ks, gy, P["river_wob"])
    watL, watR = ribbon(cf, P["river_w"], ks, wy, P["river_wob"])
    WL = [(max(x, xat(lipL, y)), y) for x, y in watL]
    return lipL, lipR, WL, watR, wy

def ripples(P, WL, WR, wy):
    out = []
    for k, u, f in P["ripples"]:
        y = wy(k)
        a, b = xat(WL, y), xat(WR, y)
        w = (b - a) * f; x = (a + b) / 2.0 + u * (b - a) - w / 2.0
        t = 2.6 * k
        out.append('<rect x="%s" y="%s" width="%s" height="%s" rx="%s" fill="%s"/>' % (n(x), n(y - t / 2), n(w), n(t), n(t / 2), P["glint"]))
    return out

def openings():
    return "".join("M%s 560V%sa%s %s 0 0 1 %s 0V560Z" % (n(X0 + i * PITCH), SPRING, n(RAD), n(RAD), n(OPEN)) for i in range(5))

def viaduct_d():
    return "M%s %sH%sV560H%sZ" % (n(X0 - 88.47), DECK, n(X0 + 5 * PITCH + 60), n(X0 - 88.47)) + openings()

def foreground(P, cid="f"):
    out = []
    out.append(path("M-20 %s H532 V520 H-20Z" % (DECK + 4), DEEP))                 # forest foot, in the valley's shadow
    out.append(path(poly(P["floor"] + [(532, 520), (-20, 520)]), SNOW))            # valley floor behind the viaduct
    out.append(path(viaduct_d(), STONE, 'fill-rule="evenodd"'))
    out.append('<rect x="-20" y="%s" width="552" height="7" fill="%s"/>' % (DECK, SNOW))
    out.append(path("M-20 %s H532 V524 H-20Z" % n(FEET), SNOW))                    # the bench in front: all piers stand on it
    lipL, lipR, WL, WR, wy = trench(P)
    # what lies behind the viaduct shows only through the arch openings; the bed is also seen in the bench in front
    out.append('<clipPath id="%so"><path d="%s"/></clipPath><clipPath id="%sr"><path d="%sM-20 %sH532V560H-20Z"/></clipPath>'
               % (cid, openings(), cid, openings(), n(FEET)))
    out.append('<g clip-path="url(#%so)">' % cid + "".join(road(P, P["road_k0"], 1.0, 14)) + "</g>")
    out.append('<g clip-path="url(#%sr)">' % cid + path(poly(lipL + lipR[::-1]), P["bank_fill"]) + path(poly(WL + WR[::-1]), P["water"])
               + "".join(ripples(P, WL, WR, wy)) + "</g>")
    # the wooded bank between road and stream hides where both come from
    out.append('<g clip-path="url(#%so)">' % cid + path(poly(P["wood"]), DEEP) + path(poly(P["wood2"]), DEEP) + "</g>")
    out += road(P, 0.985, P["k_max"], 22)
    return out

# ---------------------------------------------------------------- frame
def frame_d(P, inset=0):
    R = P["frame_r"] - inset
    a, b = inset, 512 - inset
    return "M%s %sH%sV%sa%s %s 0 0 1 -%s %sH%sa%s %s 0 0 1 -%s -%sV%sZ" % (a, a, b, b - R, R, R, R, R, a + R, R, R, R, R, a)

def bowl_d(P):
    """Inner edge of the dark valley bowl: one cubic from the left edge, split at ts and finished level at the
    centre, then mirrored, so the two halves join without a kink."""
    y0, c1, c2, yb, ts = P["bowl"]
    lerp = lambda a, b: (a[0] + (b[0] - a[0]) * ts, a[1] + (b[1] - a[1]) * ts)
    A, D = (0.0, y0), (256.0, yb)
    ab, bc, cd = lerp(A, c1), lerp(c1, c2), lerp(c2, D)
    abc, bcd = lerp(ab, bc), lerp(bc, cd)
    S = lerp(abc, bcd)
    dx = (256 - S[0]) / 3.0
    q1 = (S[0] + dx, min(yb, S[1] + dx * (S[1] - abc[1]) / (S[0] - abc[0])))
    q2 = (256 - dx, yb)
    left = [ab, abc, S, q1, q2, D]
    right = [(512 - x, y) for x, y in (q2, q1, S, abc, ab, A)]
    c = lambda p: " ".join("%s %s" % (n(x), n(y)) for x, y in p)
    return "M-20 %s H0 C%s C%s C%s C%s H532 V540 H-20Z" % (y0, c(left[:3]), c(left[3:]), c(right[:3]), c(right[3:]))

def bowl(P):
    """The valley itself closes the picture: the near, unlit banks as one dark band."""
    return [path(bowl_d(P), NIGHT)]

def scene(P, cid="f"):
    o = sky(P) + mountain(P) + flank(P) + upper_viaduct(P) + crag(P) + portal(P) + train(P) + portal_near(P)
    return o + foreground(P, cid) + bowl(P)

def inner(P, cid="f"):
    return ('<defs><clipPath id="%s"><path d="%s"/></clipPath></defs>\n<g clip-path="url(#%s)">\n%s\n</g>'
            % (cid, frame_d(P), cid, "\n".join(scene(P, cid))))

def svg(body, box="0 0 512 512", w=512, h=512, attrs=""):
    return '<svg xmlns="http://www.w3.org/2000/svg" viewBox="%s" width="%s" height="%s"%s>\n%s\n</svg>\n' % (box, w, h, attrs, body)

# ---------------------------------------------------------------- the emblem
BASE = dict(
    gap_x=[130, 300], gap_y=[85, 211], gap_clear=4.5, stars=None, halo_w=22, moon_r=19,
    # Piz Rugnux as from Berguen: long ridge from the left, clipped top, steep right side, saddle, second shoulder
    mountain=[(-10, 300), (54, 266), (100, 228), (142, 176), (192, 146), (250, 134), (272, 150), (284, 184),
              (334, 228), (354, 252), (400, 243), (438, 229), (462, 207), (500, 197), (530, 185), (530, 420), (-10, 420)],
    summit=5,
    ridge=[(238, 172), (248, 204), (224, 250), (230, 330)],
    treeline=[(-10, 324), (90, 311), (200, 291), (300, 275), (380, 263), (450, 245), (530, 237)],
    trees=[(46, 320, 62, 32), (72, 316, 44, 26)],
    deck=318, grade=2.0, portal_x=402, portal_w=17, portal_h=30, portal_ry=12, portal_ring=5, train_in=16,
    car_l=58, car_h=16, car_gap=3, car_band=5.7,
    uv_x0=204, uv_k=5, uv_pitch=38, uv_open=29, uv_crown=7, uv_batter=1.5,
    uv_ground=[(186, 3), (204, 9), (216, 27), (252, 40), (302, 46), (350, 43), (378, 33), (402, 22)],
    crag=[(380, 392), (389, 336), (392, 304), (400, 283), (413, 267), (428, None), (460, None), (530, 345), (530, 392)],
    # valley floor: the sledge run through the central arch, the Albula through the arch to its right
    k_max=2.0,
    road_x=256.0, road_hw=19.0, road_near=-12.0, road_pow=1.4, road_far=22.0, road_k0=0.40,
    road_fill=GLINT, road_ruts=[-0.36, 0.36], rut_fill=SNOW, rut_w=0.05,
    river_x=359.53, river_hw=22.0, river_w=16.0, river_eye=20.0, river_far=12.0, river_drop=20.0,
    river_k0=0.12, river_k1=2.6, river_mfar=14, river_mnear=20, river_wob=1.2,
    water=SHADE, glint=SNOW, bank_fill=GLINT,
    ripples=[(0.72, 0.0, 0.45), (0.9, 0.05, 0.5)],
    floor=[(-20, 452), (80, 456), (160, 460), (218, 462), (262, 462), (330, 462), (366, 460.5), (400, 461), (532, 450)],
    wood=[(262, 440), (262, 462), (270, 466), (281, 469.5), (300, 471), (324, 470), (338, 466), (352, 462.5), (368, 460.5), (368, 440)],
    wood2=[(366, 440), (366, 460.5), (377, 462.5), (385, 466), (392, 469), (400, 470.5), (400, 440)],
    frame_r=150, bowl=(368, (14, 474), (92, 512), 506.5, 0.8),
)

# ---------------------------------------------------------------- the icon: the same picture with less in it
ICON = dict(BASE,
    gap_x=[], gap_y=[], halo_w=30, moon_r=27,
    stars=[(75, 62, 9), (173, 33, 8), (157, 123, 9), (263, 49, 9), (51, 197, 8), (308, 57, 8), (480, 134, 9), (464, 224, 8)],
    trees=[(46, 322, 76, 40), (80, 318, 54, 32)],
    portal_w=22, portal_h=40, portal_ry=14, portal_ring=7, train_in=18,
    car_h=25, car_gap=4, car_band=9,
    uv_k=4, uv_pitch=47.5, uv_open=36, uv_crown=8,
    road_ruts=[], ripples=[],
    river_hw=24.0, river_w=20.0, river_wob=0.0,
)

# ---------------------------------------------------------------- avatar (GitHub): the icon as a full square, no clip
# GitHub masks the picture itself (rounded square for a repository or organisation, circle for a user).
GITHUB = dict(ICON, frame_r=0)

# ---------------------------------------------------------------- one colour
def mono(P, cid="m"):
    """Everything that is a thing is ink (currentColor), everything else is left open: stars, moon and ring, the
    shaded face of the mountain, the firs, both viaducts, the train, the rock rib, the stream, the valley bowl.
    Dark ink on a light page gives a cut-paper night; light ink on a dark page gives the lit things themselves."""
    W = P["mono_w"]
    ink = 'fill="currentColor"'
    line = 'fill="none" stroke="currentColor" stroke-width="%s" stroke-linejoin="round" stroke-linecap="round"' % W
    tl = P["treeline"]
    M = P["mountain"]; k = P["summit"]
    o = ['<defs><clipPath id="%s"><path d="%s"/></clipPath>' % (cid, frame_d(P))]
    # sky side of the treeline; hillside left of the rock rib and above the hollow under the upper viaduct
    o.append('<clipPath id="%ss"><path d="%s"/></clipPath>' % (cid, poly(tl + [(530, -10), (-10, -10)])))
    c = crag_pts(P)
    g = [q for q in uv_ground(P) if q[0] < c[1][0] - 12]
    hill = [(150, 200), (c[2][0] - 7, 200), (c[2][0] - 7, c[2][1]), (c[1][0] - 7, c[1][1])] + g[::-1] + [(150, g[0][1])]
    o.append('<clipPath id="%sh"><path d="%s"/></clipPath>' % (cid, poly(hill)))
    px, w, y, s, ry = portal_geom(P)
    o.append('<clipPath id="%st"><path d="M0 0H%sV512H0Z"/></clipPath></defs>' % (cid, n(px + w - 4)))
    o.append('<g clip-path="url(#%s)">' % cid)
    o.append('<g %s>' % ink + "".join('<circle cx="%s" cy="%s" r="%s"/>' % st for st in P["stars"]) + "</g>")
    o.append('<circle cx="%s" cy="%s" r="%s" %s/>' % (MX, MY, P["moon_r"], ink))
    o.append('<circle cx="%s" cy="%s" r="%s" fill="none" stroke="currentColor" stroke-width="%s"/>' % (MX, MY, HR, P["mono_ring"]))
    # mountain: shaded face solid, lit face left open under its skyline
    o.append('<g clip-path="url(#%ss)">' % cid + path(poly(M[:k + 1] + P["ridge"] + [(-10, 420)]), "currentColor")
             + '<path d="M%s" %s/>' % (pts(M[:-2]), line) + "</g>")
    o.append('<path d="M%s" %s/>' % (pts(tl), line))
    # upper viaduct and train
    o.append('<g clip-path="url(#%sh)">' % cid + path(poly(uv_body(P)) + uv_arches(P), "currentColor", 'fill-rule="evenodd"') + "</g>")
    top = DECK - P["mono_gap"]                                                            # the slope its piers stand on
    o.append(path(poly([(-10, g[0][1] + 34)] + g + [(c[1][0] - 7, c[1][1]), (xat(c[4::-1], top) - 7, top), (-10, top)]), "currentColor"))
    L, H, gap = P["car_l"], P["car_h"], P["car_gap"]
    x0, cx, cy = train_box(P)
    d = ""
    for i in range(3):
        x = x0 + i * (L + gap); r = H * 0.26; t = cy - 4 - H
        d += "M%s %sh%sa%s %s 0 0 1 %s %sv%sa%s %s 0 0 1 -%s %sh-%sa%s %s 0 0 1 -%s -%sv-%sa%s %s 0 0 1 %s -%sZ" % (
            n(x + r), n(t), n(L - 2 * r), n(r), n(r), n(r), n(r), n(H - 2 * r), n(r), n(r), n(r), n(r), n(L - 2 * r), n(r), n(r), n(r), n(r), n(H - 2 * r), n(r), n(r), n(r), n(r))
        d += "M%s %sh%sv%sh-%sZ" % (n(x + 7), n(t + H * 0.28), n(L - 14), n(P["car_band"]), n(L - 14))
    o.append('<g clip-path="url(#%st)"><g transform="rotate(%s %s %s)">' % (cid, n(P["grade"]), n(cx), n(cy)) + path(d, "currentColor", 'fill-rule="evenodd"') + "</g></g>")
    # rock rib with the tunnel mouth bitten out of its edge; it stops short of the lower deck
    yt, yb = y - s - ry, y + 1
    e = lambda yy: xat(c[4::-1], yy)
    top = DECK - P["mono_gap"]
    rib = "M%s %sL%s %sL%s %sH%sV%sa%s %s 0 0 0 -%s -%sH%sL%sV%sZ" % (
        n(e(top)), n(top), n(c[1][0]), n(c[1][1]), n(e(yb)), n(yb), n(px + w), n(yt + ry), n(ry), n(ry), n(ry), n(ry), n(e(yt)), pts(c[4:8]), n(top))
    o.append(path(rib, "currentColor"))
    # lower viaduct, the stream in its bed, the bowl
    o.append(path(viaduct_d(), "currentColor", 'fill-rule="evenodd"'))
    for x, yy, ww in P["mono_ripples"]:                                                   # the stream: water marks under its arch
        o.append('<rect x="%s" y="%s" width="%s" height="6" rx="3" %s/>' % (x, yy - 3, ww, ink))
    o.append(path(bowl_d(P), "currentColor"))
    o.append('<path d="%s" fill="none" stroke="currentColor" stroke-width="%s"/>' % (frame_d(P), 2 * P["mono_frame"]))
    o.append("</g>")
    return "\n".join(o)

MONO = dict(ICON,
    stars=[(75, 62, 7), (173, 33, 6), (157, 123, 7), (263, 49, 7), (51, 197, 6), (308, 57, 6), (480, 134, 7), (30, 130, 5)],
    moon_r=24, mono_ring=12, mono_w=8, mono_gap=9, mono_frame=7,
    portal_h=36, mono_ripples=[(350, 470, 20), (341, 484, 36)],
)

# ---------------------------------------------------------------- wordmark and lockups
LETTERS = [("M0 0V80M0 40A40 40 0 0 1 40 0", 40), ("M0 0V40a40 40 0 0 0 80 0V0M80 0V80", 80),
           ("M80 40a40 40 0 1 0 -80 0a40 40 0 1 0 80 0M80 0V92A40 40 0 0 1 8 116", 80), ("M0 0V80M0 40a40 40 0 0 1 80 0V80", 80),
           ("M0 0V40a40 40 0 0 0 80 0V0M80 0V80", 80), ("M0 0L70 80M70 0L0 80", 70)]
LETTER_GAP, STROKE = 36, 22

def word(colour):
    o, x = ['<g fill="none" stroke-width="%s" stroke-linecap="round" stroke-linejoin="round">' % STROKE], 0
    for d, w in LETTERS:
        o.append('<path transform="translate(%s 0)" d="%s" stroke="%s"/>' % (x, d, colour)); x += w + LETTER_GAP
    return "".join(o) + "</g>"

# The word is the viaduct continued: scaled so that its 'n' IS one bay of the foreground viaduct (stroke = pier
# width, inner arch = the opening) and set at the level where the arches coincide (crown 408.47, springline 446).
# Its x-height then tops out on the deck top (380) and the letters stand on the emblem's base line (512).
WORD_S = PITCH / 80.0
WORD_Y = DECK + STROKE / 2.0 * WORD_S
WORD_X = 512 + 54 + STROKE / 2.0 * WORD_S
PAD = 40
LOCK_W = WORD_X + (610 + STROKE / 2.0) * WORD_S
LOCK_H = WORD_Y + (116 + STROKE / 2.0) * WORD_S

def lockup(dark, cid="f"):
    w, h = LOCK_W + 2 * PAD, LOCK_H + 2 * PAD
    body = '<rect x="%s" y="%s" width="%s" height="%s" fill="%s"/>\n' % (-PAD, -PAD, n(w), n(h), PAGE_DARK) if dark else ""
    body += inner(BASE, cid) + '\n<g transform="translate(%s %s) scale(%s)">%s</g>' % (n(WORD_X), n(WORD_Y), "%.4f" % WORD_S, word(SNOW if dark else NIGHT))
    return body, "%s %s %s %s" % (-PAD, -PAD, n(w), n(h)), n(w), n(h)

# ---------------------------------------------------------------- files
def nest(body, box, x, y, w, h):
    return '<svg x="%s" y="%s" width="%s" height="%s" viewBox="%s">%s</svg>' % (x, y, w, h, box, body)

def build(out):
    files = {}
    files["rugnux-logo.svg"] = svg(inner(BASE))
    files["rugnux-icon.svg"] = svg(inner(ICON))
    files["rugnux-github.svg"] = svg(inner(GITHUB))
    files["rugnux-mono.svg"] = svg(mono(MONO), attrs=' color="%s"' % NIGHT)
    files["rugnux-wordmark.svg"] = svg(word(NIGHT), "-20 -20 650 180", 650, 180).replace(">\n<", "><")
    for name, dark in (("rugnux-lockup.svg", False), ("rugnux-lockup-dark.svg", True)):
        body, box, w, h = lockup(dark)
        files[name] = svg(body, box, w, h)
    for name, s in files.items():
        with open(os.path.join(out, name), "w") as f:
            f.write(s)
    return files

def square(body, box, bg=None, side=1024, margin=40):
    """A wide drawing on a square page (qlmanage only makes square thumbnails)."""
    bw, bh = [float(v) for v in box.split()[2:]]
    w = side - 2 * margin; h = w * bh / bw
    r = '<rect width="%s" height="%s" fill="%s"/>' % (side, side, bg) if bg else ""
    return svg(r + nest(body, box, margin, n((side - h) / 2.0), w, n(h)), "0 0 %s %s" % (side, side), side, side)

def overview():
    S = 1800
    lb, lbox, lw, lh = lockup(False, "o1")
    db, dbox, dw, dh = lockup(True, "o2")
    ratio = float(lh) / float(lw)
    o = ['<rect width="%s" height="%s" fill="#ffffff"/>' % (S, S), '<rect y="600" width="%s" height="530" fill="%s"/>' % (S, PAGE_DARK)]
    sq = "0 0 512 512"
    o.append(nest(inner(BASE, "o3"), sq, 40, 40, 520, 520))
    o.append(nest(inner(ICON, "o4"), sq, 640, 40, 520, 520))
    o.append('<g color="%s">%s</g>' % (NIGHT, nest(mono(MONO, "o5"), sq, 1240, 40, 520, 520)))
    o.append('<g color="#ffffff">%s</g>' % nest(mono(MONO, "o6"), sq, 40, 645, 440, 440))
    o.append(nest(db, dbox, 560, n(865 - 1160 * ratio / 2), 1160, n(1160 * ratio)))
    o.append(nest(lb, lbox, 40, 1190, 1000, n(1000 * ratio)))
    for row, (P, y) in enumerate(((BASE, 1180), (ICON, 1470))):
        x = 1100
        for i, s in enumerate((256, 128, 64, 32, 16)):
            o.append(nest(inner(P, "s%d%d" % (row, i)), sq, x, y, s, s)); x += s + 20
    return svg("\n".join(o), "0 0 %s %s" % (S, S), S, S)

def render(out, files):
    pv = os.path.join(out, "preview")
    os.makedirs(pv, exist_ok=True)
    jobs = {"rugnux-logo": (files["rugnux-logo.svg"], 1024), "rugnux-icon": (files["rugnux-icon.svg"], 1024), "rugnux-github": (files["rugnux-github.svg"], 1024),
            "rugnux-mono": (svg('<rect width="512" height="512" fill="#ffffff"/><g color="%s">%s</g>' % (NIGHT, mono(MONO))), 1024),
            "rugnux-mono-dark": (svg('<rect width="512" height="512" fill="%s"/><g color="#ffffff">%s</g>' % (PAGE_DARK, mono(MONO))), 1024),
            "rugnux-wordmark": (square(word(NIGHT), "-20 -20 650 180", "#ffffff"), 1024),
            "rugnux-lockup": (square(lockup(False)[0], lockup(False)[1], "#ffffff"), 1024),
            "rugnux-lockup-dark": (square(lockup(True)[0], lockup(True)[1], PAGE_DARK, margin=0), 1024),
            "overview": (overview(), 1800)}
    with open(os.path.join(pv, "overview.svg"), "w") as f:
        f.write(jobs["overview"][0])
    tmp = tempfile.mkdtemp(prefix="rugnux")          # fresh names: Quick Look caches thumbnails by path
    try:
        for name, (s, size) in jobs.items():
            src = os.path.join(tmp, name + ".svg")
            with open(src, "w") as f:
                f.write(s)
            subprocess.run(["qlmanage", "-t", "-s", str(size), "-o", tmp, src], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
            big = os.path.join(pv, name + ("-1024.png" if size == 1024 else ".png"))
            shutil.move(src + ".png", big)
            if name in ("rugnux-logo", "rugnux-icon", "rugnux-github"):
                for z in (256, 128, 64, 32, 16):
                    subprocess.run(["sips", "-Z", str(z), big, "--out", os.path.join(pv, "%s-%d.png" % (name, z))],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    out = args[0] if args else os.path.dirname(os.path.abspath(__file__))
    os.makedirs(out, exist_ok=True)
    files = build(out)
    if "--no-render" not in sys.argv and shutil.which("qlmanage") and shutil.which("sips"):
        render(out, files)
