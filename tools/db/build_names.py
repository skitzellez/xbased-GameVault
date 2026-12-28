#!/usr/bin/env python3
"""xbased's list of games' full names (native/app/ui/title_names.inc).

  build_names.py <MobCatsOGXboxTitleIDs.db> <repo>

A disc's certificate holds 40 characters of name, and many hold an
abbreviation ("LOTR3", "DJFFNY", "NFS:Underground") or nothing at all. The
list gives the full name of each release, read from the database of
https://github.com/MobCat/MobCats-original-xbox-game-list (every retail
disc's title ID, certificate name, regions and version beside its name).

A name is looked up by the title ID and the certificate's own name, so a
modified disc, a prototype or a homebrew that borrowed a game's title ID
keeps the name it gives itself. Where a title ID has several (a sequel's
French or German name, the USA's and Europe's), the regions and version
tell them; the plainest of them stands for the releases not known.

- "Series: Game: Subtitle" is written "Series: Game - Subtitle".
- A disc that names itself in Japanese, Korean or Chinese keeps that name.
- A licence's or an author's name before the game's (LICENCES: Tom Clancy's,
  Disney's) is left out where the disc leaves it out.
- FIXES and KEEP hold the few the database gives in a way that doesn't help.
"""
import collections, os, re, sqlite3, sys, unicodedata

FIXES = {
    # the database's name, as full() writes it: the one the game is known by
    "Bicycle Casino Includes: Texas Hold'em": 'Bicycle Casino',
    'Braveknight: Leverant Yeongungjeon': 'Braveknight: Leverant Eiyuuden',     # Korea's, spelled out in letters
    '187: Ride or Die': '187 Ride or Die',
    'Close Combat: First to Fight - United States Marines': 'Close Combat: First to Fight',
    'Codename: Kids Next Door - Operation - V.I.D.E.O.G.A.M.E.':
        'Codename: Kids Next Door - Operation: V.I.D.E.O.G.A.M.E.',
    'Gun Valkyrie': 'Gunvalkyrie',
    'Gunmetal': 'Gun Metal',
    'Halo: Jeonjaengui Seomak': 'Halo: Combat Evolved',     # the same
    'Migong Zhengfuzhe': 'Metal Dungeon',                   # the same, Taiwan's
    'Nemo-reul Chajaseo': 'Finding Nemo',
    'Night Caster II: Equinox': 'NightCaster II: Equinox',
    'Night Caster: Defeat the Darkness': 'NightCaster: Defeat the Darkness',
    'SRS: Street Racing Syndicate': 'Street Racing Syndicate',
    'SpongeBob SquarePants: The Movie': 'The SpongeBob SquarePants Movie',
    'TY the Tasmanian Tiger: Night of the Quinkan': 'TY the Tasmanian Tiger 3: Night of the Quinkan',
    'WCR: World Championship Rugby': 'World Championship Rugby',
    'Xbox Live Starter Kit Disc / Zunou Taisen Live': 'Zunou Taisen Live',
}
LICENCES = ("Nickelodeon ", "Disney/Pixar ", "DreamWorks ", "Disney's ", "Tom Clancy's ", "James Cameron's ",
            "Marc Ecko's ", "MTV ", "Motor Trend Presents ", "American McGee Presents ", "Dr. Seuss' ",
            "Splat Magazine ", "Lara Croft ")
KEEP = {
    # (title ID, certificate name): the disc's own name says more
    ('48450004', 'Melbourne Cup Challenge'),    # one disc, sold as Frankie Dettori Racing in Europe
    ('4D530004', 'Xbox Halo Demo Disc'),
    ('545100FA', "Bob L'éponge : Silence on tourne!"),
}


def latin(s):
    return all(ord(c) < 0x250 or 0x2000 <= ord(c) < 0x2200 for c in s)


def full(name, own):
    n = ' '.join(unicodedata.normalize('NFC', name).split())
    n = n.split(' ~ ')[0]                       # one name in one region, another in the rest
    n = re.sub(r'\bR:(?=\S)', 'R: ', n)         # R: Racing Evolution
    n = re.sub(r': [a-z][a-z ]*$', '', n)       # a Korean subtitle spelled out in letters
    for x in LICENCES:
        if n.startswith(x) and re.split("['/ ]", x)[0].lower() not in own.lower():
            n = n[len(x):]
    p = n.split(': ')
    n = p[0] if len(p) == 1 else p[0] + ': ' + ' - '.join(p[1:])
    return FIXES.get(n, n)


def main():
    db, repo = sys.argv[1], sys.argv[2]
    c = sqlite3.connect('file:%s?mode=ro' % db.replace('\\', '/'), uri=True)
    games = collections.defaultdict(dict)       # (id, disc's name) -> {(regions, version): names}
    for tid, own, name, reg, ver in c.execute(
            'select Title_ID, Title_Name, Full_Name, Region, Version from TitleIDs order by XBE_MD5'):
        own = '' if own in (None, 'None') else own
        k = (tid.upper(), own)
        if not name or name == 'None' or not latin(own) or k in KEEP:
            continue
        m = re.match(r'\((\d)\)', reg)
        games[k].setdefault((int(m.group(1)) if m else 0, int(ver, 16)), []).append(full(name, own))
    rows = []
    for (tid, own), rel in games.items():
        count = collections.Counter(n for l in rel.values() for n in l)
        # the name for any release: a North American or worldwide one's, else
        # Europe's, the most common (the lowest version's of several)
        west = collections.Counter(n for (r, _), l in rel.items() if r & 1 for n in l)
        euro = collections.Counter(n for (r, _), l in rel.items() if r & 4 for n in l)
        first = {}
        for (_, v), l in sorted(rel.items(), key=lambda x: -x[0][1]):
            first.update((n, v) for n in l)
        pick = west or euro or count
        plain = max(sorted(pick), key=lambda n: (pick[n], count[n], -first[n]))
        for (r, v), l in sorted(rel.items()):
            here = collections.Counter(l)
            n = max(sorted(here), key=lambda n: (here[n], n == plain))
            if n != plain:
                rows.append((tid, own, 0, r, v, n))
        if plain != own.strip() or any(x[0] == tid and x[1] == own for x in rows):
            rows.append((tid, own, 1, 0, 0, plain))
    rows.sort(key=lambda x: (x[0], x[1].lower(), x[1], x[2], x[3], x[4]))
    q = lambda s: '"' + s.replace('\\', '\\\\').replace('"', '\\"') + '"'
    out = os.path.join(repo, 'native', 'app', 'ui', 'title_names.inc')
    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('/* The games\' full names, made by tools/db/build_names.py: the title ID, the\n'
                ' * regions and version (0, 0: any other), the certificate\'s name, the full one. */\n')
        for tid, own, _, r, v, n in rows:
            f.write('{0x%s, %d, %d, %s, %s},\n' % (tid, r, v, q(own), q(n)))
    print(len(rows), 'names in', out)


main()
