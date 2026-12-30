from PIL import Image, ImageDraw, ImageFont

format = "UDZO"
files = ["build/Image Compressor.app"]
symlinks = {"Applications": "/Applications"}
icon = "AppIcon.icns"
window_rect = ((180, 160), (640, 360))
icon_size = 104
text_size = 13
icon_locations = {"Image Compressor.app": (150, 169), "Applications": (490, 169)}
background = "build/install.png"

canvas = Image.new("RGB", (1280, 720), "#eef4ff")
draw = ImageDraw.Draw(canvas)
def label(y, text, size, color, face=0):
    font = ImageFont.truetype("/System/Library/Fonts/Helvetica.ttc", size * 2, index=face)
    draw.text((640, y*2), text, font=font, fill=color, anchor="mm")

blue = "#205cf0"
label(32, "R O   T O O L S", 12, blue, 1)
label(70, "Install Image Compressor", 28, "#142039", 1)
draw.line([(554,338),(726,338)], fill=blue, width=12)
draw.line([(682,294),(726,338),(682,382)], fill=blue, width=12, joint="curve")
label(310, "Drag Image Compressor into Applications.", 18, "#233959")
canvas.save("build/install@2x.png")
canvas.resize((640,360), Image.Resampling.LANCZOS).save(background)
