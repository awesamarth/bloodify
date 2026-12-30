# Draws background.jpg and writes DS_Store: how Finder shows the disk image. Both are kept, release.sh only copies them.
#   pip install ds_store mac_alias; python3 app/bloodify/dmg/make.py
import os, subprocess, tempfile
from ds_store import DSStore
from mac_alias import Alias

here = os.path.dirname(os.path.abspath(__file__))
chrome = '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome'
picture, layout = here + '/background.jpg', here + '/DS_Store'
run = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

with tempfile.TemporaryDirectory() as tmp:
    tmp = os.path.realpath(tmp); drawn = tmp + '/drawn.png'
    run(chrome, '--headless=new', '--user-data-dir=' + tmp + '/chrome', '--allow-file-access-from-files', '--hide-scrollbars',
        '--force-device-scale-factor=2', '--window-size=3440,1700', '--screenshot=' + drawn, 'file://' + here + '/background.html')
    # Two pixels to a point.
    run('sips', '-s', 'dpiWidth', '144', '-s', 'dpiHeight', '144', '-s', 'format', 'jpeg', '-s', 'formatOptions', '90', drawn, '--out', picture)

    # Finder finds the picture by the volume's name and its path there, so they are taken from a real volume.
    image, at = tmp + '/i.dmg', tmp + '/at'
    os.makedirs(tmp + '/root/.background')
    run('cp', picture, tmp + '/root/.background/')
    run('hdiutil', 'create', '-volname', 'Bloodify', '-srcfolder', tmp + '/root', '-fs', 'HFS+', image)
    run('hdiutil', 'attach', '-nobrowse', '-noautoopen', '-readonly', '-mountpoint', at, image)
    try:
        alias = Alias.for_file(at + '/.background/background.jpg')
    finally:
        run('hdiutil', 'detach', at)
    alias.volume.posix_path = '/Volumes/Bloodify'

    if os.path.exists(layout): os.remove(layout)
    with DSStore.open(layout, 'w+') as s:
        s['.']['vSrn'] = ('long', 1)
        s['.']['bwsp'] = dict(ShowStatusBar=False, ShowToolbar=False, ShowTabView=False, ShowPathbar=False, ShowSidebar=False,
            ContainerShowSidebar=False, PreviewPaneVisibility=False, SidebarWidth=0, WindowBounds='{{300, 300}, {660, 428}}')
        s['.']['icvp'] = dict(viewOptionsVersion=1, backgroundType=2, backgroundImageAlias=alias.to_bytes(),
            backgroundColorRed=0.0, backgroundColorGreen=0.0, backgroundColorBlue=0.0, gridOffsetX=0.0, gridOffsetY=0.0,
            gridSpacing=100.0, arrangeBy='none', showIconPreview=False, showItemInfo=False, labelOnBottom=True,
            textSize=13.0, iconSize=104.0, scrollPositionX=0.0, scrollPositionY=0.0)
        s['Bloodify.app']['Iloc'] = (175, 200)
        s['Applications']['Iloc'] = (485, 200)
