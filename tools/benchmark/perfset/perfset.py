"""The performance set for an autotest's mkplaylist.py: entries(<folder for the movies>) gives (name, ROM on the card, whether it has a state,
frames, pictures, movie file name, slot-2 accessory for playlist field 20) for every line of perfset.txt."""
import os, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))

def read():
    r = []
    for l in open(os.path.join(HERE, "perfset.txt"), encoding="utf-8"):
        if not l.strip() or l[0] == "#": continue
        n, game, scene, rom, frames, lo, shots, hz, start, slot2 = (l.rstrip("\n").split("|") + [""])[:10]
        r.append(dict(name=n, game=game, scene=scene, rom=rom, frames=int(frames), lo=int(lo), shots=[int(x) for x in shots.split(",")], hz=float(hz),
                      state=start == "state", slot2=slot2))
    return r

def entries(movies):
    os.makedirs(movies, exist_ok=True)
    r = read()
    for e in r:
        e["movie"] = "perf_%s.dmv" % e["name"]
        subprocess.run([sys.executable, os.path.join(HERE, "../../coldboot/mkmovie.py"), os.path.join(HERE, "movies", e["name"] + ".txt"),
                        os.path.join(movies, e["movie"])], check=True, stdout=subprocess.DEVNULL)
    return r
