# made-up stand-in for the disc's data.zip (stored entries, the layout overlay_codex.c reads); no game text
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1], 'w', zipfile.ZIP_STORED)
z.writestr('CA/RES/BINK_SUBTITLES.DB', b'\x01\x00font.bmf\x00Bink\x00Zebras ruled the clouds.\x00Every gull paid a toll to fly.\x00Short\x00Later line that is long enough.\x00')
z.writestr('ca/res/pandoramsshdocks_screen.db', b'\x00PICK ONE MISSION NOW\x00Fog rolls over the docks every night.\x00var x; goto Y\x00')
z.writestr('ca/res/pandorashdockssummary_screen.db', b'\x00~[bullet]Sink the barge\x00~[bullet]x\x00')
z.writestr('ca/res/sh_docks.sdb', b'\x00Play dialogue SH_Docks_001_OZZIE.wav with subtitle We fly at dawn and we fly fast, partner.\x00'
           b'Play dialogue SH_Docks_002_OZZIE.wav with subtitle BugBug: Ozzie: this is a placeholder line, ignore it.\x00'
           b'Play dialogue SH_Docks_003_NEUTRAL.wav with subtitle Generic voices never get a page of their own.\x00')
z.writestr('ca/res/config/airplanelist_player.dat', b'(none)\r\nPF_SkyCutter\r\nPF_SkyCutter_Upgrade\r\nPF_SkyCutter_MP\r\n')
z.writestr('ca/res/zepspawner_iron_gulls.db', b'x'); z.writestr('ca/res/zepspawner_amb_cargo.db', b'x')
z.close()
