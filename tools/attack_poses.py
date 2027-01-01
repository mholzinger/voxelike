"""Bake attack silhouettes in model space. Positive y faces the target."""

ANIMATED = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"


def deform(kind, phase, x, y, z, height):
    """Return a destination in the 8x8 footprint for one source voxel."""
    edge = min(x, 7-x)
    top = height - 1 - z
    wind, hit, recover = phase == 0, phase == 1, phase == 2

    if kind == 'B':  # Fold up, beat down, then lift away from the dive.
        wing = max(0, 3-edge)
        if wind:
            return x, y-wing//2, z+wing
        if hit:
            return x, y+2-wing, z+1-wing
        return x, y+1, z+1+wing//2
    if kind == 'I':  # Sink into the feet, then thrust the two icy fists.
        if wind:
            return x, y, z*3//4
        if edge <= 1 and 2 <= z <= 5:
            return x, y+(3 if hit else 1), z+(1 if hit else 0)
        return x, y, z
    if kind == 'S':  # Keep the coil planted. Pull the neck back before biting.
        if z >= 3:
            bend = min(z-2, 3)
            return x+(-1 if wind else 1), y+(-bend if wind else 1), z+(-1 if hit else 0)
        return x, y, z
    if kind == 'T':  # One fist comes up over the shoulder, then through.
        if x <= 1 and 3 <= z <= 7:
            return x, y+(-1 if wind else 3 if hit else 1), z+(4 if wind else 2 if hit else 1)
        if x >= 6 and 3 <= z <= 7:
            return x, y+(1 if wind else -1), z
        return x, y, z-(1 if hit and z > 2 else 0)
    if kind == 'D':  # Raise the snout away from the lower jaw and flare wings.
        if top <= 4:
            return x, y+(-2 if wind else 1 if hit else -1), z+(1 if wind else 2 if hit else 0)
        if top == 5 and edge == 2 and hit:
            return x, y, z+1
        if edge <= 1 and 5 <= top <= 8:
            return x, y-(1 if wind else 0), z+(1 if wind else 3 if hit else -1)
        return x, y, z
    if kind == 'A':  # Slosh up, spread into a low wave, then rebound.
        if wind:
            return x, y-1, z+1
        if hit:
            return x, y+z//2, z*2//3
        return x, y, z+int(edge >= 2)
    if kind in 'CQU':  # Rear on the hind legs. The unicorn bows its horn.
        if wind:
            return x, y-1, z+max(0, y-3)//2
        if kind == 'U' and top <= 5:
            return x, y+1, z-(2 if hit else 1)
        if hit:
            return x, y, z+(2 if y >= 5 and z <= 3 else 0)
        return x, y, z+int(y >= 5)
    if kind == 'E':  # Snap the long neck down toward the target.
        if top <= 3:
            return x, y+(-2 if wind else 1), z+(0 if wind else -2 if hit else -1)
        return x, y, z
    if kind in 'FX':  # Open around a hinge at the back, then snap shut.
        jaw = 3 if kind == 'X' else 6
        if z >= jaw:
            gap = (y+1)//2 if wind else 0 if hit else y//3
            return x, y+int(hit), z+gap
        return x, y, z
    if kind in 'GK':  # Lift the wingtips, tuck the wings and lead with talons.
        if edge < 2:
            return x, y-int(hit), z+((2-edge) if wind else -1 if hit else 1)
        return x, y+(2 if hit and z < 3 else 0), z+int(wind)
    if kind in 'HOJYZ':
        # The arm bands follow the shoulder heights in creatures.txt.
        shoulder = {'H': 4, 'O': 5, 'J': 4, 'Y': 6, 'Z': 4}[kind]
        if edge == 0 and shoulder-2 <= z <= shoulder+1:
            if kind == 'Z':
                return x, y+(-1 if wind else 2 if hit else 0), z+(2 if hit else 1)
            if kind == 'J':
                if recover:
                    return x, y+1, z+1
                lead = (x == 0) == hit
                return x, y+(2 if lead else -1), z+(3 if lead else 1)
            if kind == 'Y' or (x == 0) == (kind == 'H'):
                return x, y+(0 if wind else 2 if hit else 1), z+(4 if wind else 0 if hit else 1)
        return x, y+int(hit and top < 4), z-int(hit and z > 1)
    if kind in 'LN':  # Reach from one shoulder for gold or from both for gear.
        if (x == 2 if kind == 'L' else edge == 0) and 3 <= z <= 5:
            return x, y+(-1 if wind else 3 if hit else 1), z+(2 if recover else 1)
        return x, y-int(wind and z > 3), z-int(hit and z > 1)
    if kind == 'M':  # The crown of snakes fans forward over the eyes.
        if top < 3:
            return x, y+(-1 if wind else 3 if hit else 1), z+int(wind and edge < 2)
        return x, y, z
    if kind in 'PW':  # Lift off the ground and reach past the cloak.
        if edge < 2 and 1 <= z <= 4:
            return x, y+(3 if hit else -1 if wind else 1), z+(2 if hit else 1)
        return x, y, z+(2 if wind else int(hit))
    if kind == 'R':
        if z >= 3:
            return x, y+(-1 if wind else 2 if hit else 1), z-int(hit)
        return x, y, z
    if kind == 'V':  # Draw the cloak back before the bite.
        if top < 4:
            return x, y+int(hit), z-int(hit)
        if edge <= 1:
            return x, y+(-2 if wind else 2 if hit else 1), z+int(wind)
        return x, y, z
    raise ValueError(kind)


def poses(kind, source):
    height = max(len(col) for row in source for col in row)
    for phase in range(3):
        model = [[[] for _ in range(8)] for _ in range(8)]
        for x, row in enumerate(source):
            for y, col in enumerate(row):
                for z, material in enumerate(col):
                    if not material:
                        continue
                    a, b, c = deform(kind, phase, x, y, z, height)
                    # Compress against footprint edges, keeping the front colour.
                    dest = model[max(0, min(7, a))][max(0, min(7, b))]
                    c = max(0, min(13, c))
                    dest.extend([0] * (c+1-len(dest)))
                    dest[c] = material
        join_parts(model)
        yield model


def join_parts(model):
    """Fill short gaps at joints. Prefer the back so open jaws stay open."""
    points = {(x, y, z) for x, row in enumerate(model)
              for y, col in enumerate(row) for z, m in enumerate(col) if m}
    groups = []
    while points:
        group = [points.pop()]
        for x, y, z in group:
            for p in ((x-1,y,z), (x+1,y,z), (x,y-1,z), (x,y+1,z), (x,y,z-1), (x,y,z+1)):
                if p in points:
                    points.remove(p)
                    group.append(p)
        groups.append(group)
    body = max(groups, key=len)
    for group in groups:
        if group is body:
            continue
        distance, _, start, end = min(
            (abs(x-a)+abs(y-b)+abs(z-c), y+b, (x,y,z), (a,b,c))
            for x,y,z in body for a,b,c in group)
        if distance > 3:
            raise ValueError(f"Detached attack part at {end}")
        x, y, z = start
        material = model[x][y][z]
        pos = list(start)
        for axis in range(3):
            while pos[axis] != end[axis]:
                pos[axis] += 1 if end[axis] > pos[axis] else -1
                x, y, z = pos
                col = model[x][y]
                col.extend([0] * (z+1-len(col)))
                if not col[z]:
                    col[z] = material
