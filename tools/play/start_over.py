#!/usr/bin/env python3
"""start_over.py PLAY DRIVE BACKUP START -- command...: PLAY_FRESH of play-best.sh, the last step before the game.

The game takes the highest version of a save it finds, so the start save must not lie among the old ones. A copy of the start save is made
beside the backup, and then it and DRIVE/saves change places in one step of the disk: a break leaves either the old saves in the slot or the
start save, never none. The old ones are in PLAY/backups/replaced-<name> afterwards; nothing is deleted. Then this process becomes the command.
Not while a game plays in the slot (the launcher's own lock: xn_slot.m, take). Exit code 2: nothing was changed and nothing starts.
"""
import ctypes, fcntl, os, shutil, subprocess, sys

RENAME_SWAP = 2   # sys/stdio.h


def stop(why):
    print(f"{why}: the game was not started", file=sys.stderr)
    sys.exit(2)


def containers(d, depth=0):
    """The folder whose folders hold v<n>/manifest, as seed_save_snapshot in xnative_run.m looks for it. None: a start save without saves."""
    inside = [e.path for e in sorted(os.scandir(d), key=lambda e: e.name) if e.is_dir() and not e.name.startswith(".")]
    if any(v.startswith("v") and os.path.exists(f"{c}/{v}/manifest") for c in inside for v in os.listdir(c)):
        return d
    return next((found for c in inside if depth < 5 and (found := containers(c, depth + 1))), None)


def main():
    play, drive, backup, start = map(os.path.abspath, sys.argv[1:5])
    command = sys.argv[sys.argv.index("--") + 1:]
    saves = drive + "/saves"
    for root, d in (play, drive), (os.path.realpath(play), os.path.realpath(drive)):
        if d.startswith(root + "/"):
            os.makedirs(play + "/slots/playing", exist_ok=True)
            lock = open(play + "/slots/playing/" + d[len(root) + 1:].replace("/", "+") + ".lock", "a")   # let go when the command begins: it takes the lock itself
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError:
                stop("This slot is being played already")
            break
    if os.path.islink(saves):
        stop(f"{saves} is a link")
    aside = f"{os.path.dirname(backup)}/replaced-{os.path.basename(backup)}"
    while os.path.lexists(aside):
        aside += "+"
    try:
        source = containers(start)
        if source:
            subprocess.run(["/bin/cp", "-cRp", source, aside], check=True)
            subprocess.run(["/bin/chmod", "-R", "u+w", aside], check=True)
        else:
            os.mkdir(aside)
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.renamex_np(os.fsencode(aside), os.fsencode(saves), RENAME_SWAP):
            raise OSError(ctypes.get_errno(), os.strerror(ctypes.get_errno()))
    except (OSError, subprocess.CalledProcessError) as e:   # the two have not changed places: what lies aside is our copy of the start save
        shutil.rmtree(aside, ignore_errors=True)
        stop(f"the old saves could not be moved aside ({e})")
    print(f"the saves so far: {aside}", flush=True)
    os.execvp(command[0], command)


main()
