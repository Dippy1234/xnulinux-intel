#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
macos-files.py DATA OUT.plist [--version 26.7.3] [--build 25G342]

The files hosted macOS needs changed on its Data volume, for x86/xnu86's files= (XnuPlatform writes them through
macOS's own APFS once the volume is mounted: Linux never writes the disk). DATA is the Data volume mounted read-only
(apfs-fuse); nothing under it is changed. What goes in, for each user with a home (and what was there is kept, these
keys merged in):

  - Users/NAME/Library/Preferences/com.apple.SetupAssistant.plist: every Setup Assistant pane marked seen, and this
    macOS's version and build as the last ones seen. A version or build it has not seen (or none) starts the
    first-login Setup Assistant (MiniBuddy) at login, and loginwindow holds the Dock and Finder until it ends; here it
    never shows a window and never ends (upstream xnulinux, tools/hosted/gui-user.py, found the same on arm64).
  - Users/NAME/Library/Preferences/com.apple.loginwindow.plist: MiniBuddyLaunch off.
  - Users/NAME/.skipbuddy: the cookie that tells Setup Assistant's per-user agents the account needs no setup.
  - Library/Preferences/com.apple.keyboardtype.plist: xnulinux's keyboard (XnuHID: vendor 0x1209, product 1) as
    ANSI, so Keyboard Setup Assistant does not ask.

Owners come from the users' own records (private/var/db/dslocal). It also prints what it found (the users' Setup
Assistant state before the change, the platform UUIDs the disk knows, the network configuration's model and names),
and a line "system-id: UUID" when the disk's own platform UUID is clear (one UUID-named keychain folder): x86/xnu86's
system_id= for this disk.
"""
import argparse, os, plistlib, re, sys

UUID = re.compile(r'^[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}$', re.I)
SEEN = ['DidSeeCloudSetup', 'DidSeePrivacy', 'DidSeeSiriSetup', 'DidSeeTouchIDSetup', 'DidSeeScreenTime',
        'DidSeeAppearanceSetup', 'DidSeeAccessibility', 'DidSeeActivationLock', 'DidSeeTermsOfAddress',
        'DidSeeIntelligence', 'DidSeeApplePaySetup', 'DidSeeAvatarSetup', 'DidSeeiCloudLoginForStorageServices',
        'DidSeeSyncSetup', 'DidSeeSyncSetup2', 'DidSeeTrueTonePrivacy', 'DidSeeWalletSetup', 'SkipFirstLoginOptimization']
VERSION_KEYS = ['LastSeenCloudProductVersion', 'LastSeenDiagnosticsProductVersion', 'LastSeenSiriProductVersion',
                'LastSeenGlassTintUpsellProductVersion', 'LastSeenIntelligenceProductVersion',
                'LastSeenSyncProductVersion', 'LastSeeniCloudStorageServicesProductVersion',
                'LastSeenAgeRangeSelectionProductVersion', 'LastPreLoginTasksPerformedVersion',
                'PreviousSystemVersion', 'InitialSetupProductVersion', 'LastLaunchedMiniBuddyForStorageServicesVersion']
BUILD_KEYS = ['LastSeenBuddyBuildVersion', 'LastPreLoginTasksPerformedBuild', 'PreviousBuildVersion',
              'InitialSetupBuildVersion']
KEYBOARD = '1-4617-0'           # XnuHID's keyboard: "<product>-<vendor>-0", as Keyboard Setup Assistant records it
ANSI = 40


def load(path):
    try:
        with open(path, 'rb') as f:
            return plistlib.load(f)
    except FileNotFoundError:
        return None
    except Exception as e:
        print(f'  {path}: unreadable ({e})')
        return None


def show(v):
    s = repr(v)
    return s if len(s) <= 60 else s[:57] + '...'


def owner(data, name):
    rec = load(os.path.join(data, 'private/var/db/dslocal/nodes/Default/users', name + '.plist'))
    try:
        return int(rec['uid'][0]), int(rec['gid'][0])
    except Exception:
        print(f'  {name}: no user record with uid and gid; 501:20 assumed')
        return 501, 20


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('data', help='the Data volume, mounted read-only')
    ap.add_argument('out', help='the plist for xnu86 files=')
    ap.add_argument('--version', default='26.7.3', help='the macOS version (ProductVersion)')
    ap.add_argument('--build', default='25G342', help='the macOS build (ProductBuildVersion)')
    a = ap.parse_args()
    data = a.data
    if not os.path.isdir(os.path.join(data, 'Users')) and os.path.isdir(os.path.join(data, 'root', 'Users')):
        data = os.path.join(data, 'root')       # apfs-fuse's layout with the volume's root as a folder
    if not os.path.isdir(os.path.join(data, 'Users')) or not os.path.isdir(os.path.join(data, 'Library')):
        sys.exit(f'macos-files: {a.data} is not a Data volume (no Users and Library)')

    files = []

    def add(rel, value, uid, gid, mode):
        files.append({'path': rel, 'data': value, 'uid': uid, 'gid': gid, 'mode': mode})

    print(f'macos-files: macOS {a.version} ({a.build}), Data volume at {data}')
    print('  .AppleSetupDone:', 'present' if os.path.exists(os.path.join(data, 'private/var/db/.AppleSetupDone'))
          else 'MISSING (the system Setup Assistant would run)')
    sc = load(os.path.join(data, 'Library/Preferences/SystemConfiguration/preferences.plist')) or {}
    names = sc.get('System', {}).get('System', {})
    print(f'  network configuration: model {sc.get("Model")!r}, computer name {names.get("ComputerName")!r}, '
          f'host name {names.get("HostName")!r}')
    try:
        old = sorted(f for f in os.listdir(os.path.join(data, 'Library/Preferences/SystemConfiguration'))
                     if 'pre-' in f or f.endswith('.old') or 'backup' in f.lower())
        if old:
            print('  older network configurations:', ', '.join(old))
    except OSError:
        pass

    uuids = set()
    users = sorted(u for u in os.listdir(os.path.join(data, 'Users'))
                   if not u.startswith('.') and u not in ('Shared', 'Guest')
                   and os.path.isdir(os.path.join(data, 'Users', u, 'Library', 'Preferences')))
    if not users:
        sys.exit('macos-files: no user with a home on this volume')
    for u in users:
        uid, gid = owner(data, u)
        home = os.path.join(data, 'Users', u)
        rel = 'Users/' + u
        print(f'user {u} ({uid}:{gid})')
        try:
            kc = sorted(d for d in os.listdir(os.path.join(home, 'Library/Keychains')) if UUID.match(d))
        except OSError:
            kc = []
        try:
            byhost = sorted({m.group(1) for f in os.listdir(os.path.join(home, 'Library/Preferences/ByHost'))
                             for m in [re.search(r'\.([0-9A-F-]{36})\.plist$', f, re.I)] if m})
        except OSError:
            byhost = []
        print('  keychain folders by platform UUID:', ', '.join(kc) or 'none')
        print('  ByHost preferences by platform UUID:', ', '.join(byhost) or 'none')
        uuids.update(k.upper() for k in kc)

        p = 'Library/Preferences/com.apple.SetupAssistant.plist'
        sa = load(os.path.join(home, p))
        if sa is None:
            print('  Setup Assistant state: none')
            sa = {}
        else:
            print('  Setup Assistant state before:')
            for k in sorted(sa):
                print(f'    {k} = {show(sa[k])}')
        sa.update({k: True for k in SEEN})
        sa.update({k: a.version for k in VERSION_KEYS})
        sa.update({k: a.build for k in BUILD_KEYS})
        sa.update({'MiniBuddyLaunchReason': 0, 'MiniBuddyShouldLaunchToResumeSetup': False,
                   'LastPrivacyBundleVersion': '2'})
        sa.setdefault('selectedFDEEscrowType', 'DeclinedFDE')
        add(rel + '/' + p, plistlib.dumps(sa, fmt=plistlib.FMT_BINARY), uid, gid, 0o600)

        p = 'Library/Preferences/com.apple.loginwindow.plist'
        lw = load(os.path.join(home, p)) or {}
        mb = {k: v for k, v in lw.items() if 'buddy' in k.lower()}
        print('  loginwindow (MiniBuddy):', ', '.join(f'{k} = {show(v)}' for k, v in sorted(mb.items())) or 'none')
        lw['MiniBuddyLaunch'] = False
        add(rel + '/' + p, plistlib.dumps(lw, fmt=plistlib.FMT_BINARY), uid, gid, 0o600)

        print('  .skipbuddy:', 'present' if os.path.exists(os.path.join(home, '.skipbuddy')) else 'none')
        add(rel + '/.skipbuddy', b'', uid, gid, 0o644)

    p = 'Library/Preferences/com.apple.keyboardtype.plist'
    kt = load(os.path.join(data, p)) or {}
    kt.setdefault('keyboardtype', {})[KEYBOARD] = ANSI
    add(p, plistlib.dumps(kt, fmt=plistlib.FMT_BINARY), 0, 0, 0o644)

    with open(a.out, 'wb') as f:
        plistlib.dump(files, f)
    print(f'macos-files: {len(files)} file(s) for xnu86 files= in {a.out}:')
    for e in files:
        print(f'  {e["path"]} ({len(e["data"])} bytes, {e["uid"]}:{e["gid"]}, mode {e["mode"]:o})')
    if len(uuids) == 1:
        print('system-id:', uuids.pop())
    else:
        print('system-id: not clear (%s)' % (', '.join(sorted(uuids)) or 'no keychain folder'))


if __name__ == '__main__':
    main()
