Overlay fonts, unmodified, SIL Open Font License 1.1 (licence text beside each):
  Limelight-Regular.ttf      Sorkin Type Co, google/fonts ofl/limelight   (display: titles, gauge numerals)
  JosefinSans-Regular.ttf    The Josefin Sans Project Authors, github.com/ThomasJockin/JosefinSansFont-master fonts/ttf
  JosefinSans-SemiBold.ttf   same                                         (body, values)
tools/bake_font.c rasterises them (stb_truetype, public domain) into the signed-distance atlas in
overlay_font.h; the fonts themselves are not shipped in the binary.
