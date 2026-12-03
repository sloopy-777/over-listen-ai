"""Save only the X desktop wallpaper pixmap, if Cinnamon supplies one."""
import sys

from PIL import Image, ImageOps
from Xlib import X, Xatom, display, error


def save(path):
    connection = display.Display()
    try:
        root = connection.screen().root
        prop = root.get_full_property(connection.intern_atom("_XROOTPMAP_ID"), X.AnyPropertyType)
        if prop is None or not len(prop.value):
            return
        pixmap = connection.create_resource_object("pixmap", int(prop.value[0]))
        size = pixmap.get_geometry()
        layout = next(fmt for fmt in connection.display.info.pixmap_formats if fmt.depth == size.depth)
        if size.depth != 24 or layout.bits_per_pixel != 32 or connection.display.info.image_byte_order != X.LSBFirst:
            return
        pixels = pixmap.get_image(0, 0, size.width, size.height, X.ZPixmap, 0xffffffff)
        Image.frombytes("RGB", (size.width, size.height), pixels.data, "raw", "BGRX").save(path)
    except error.XError:
        # The desktop can replace its pixmap while a slideshow is advancing.
        pass
    finally:
        connection.close()


def apply(path):
    # This connection owns a pixmap on the temporary server only.
    connection = display.Display()
    try:
        screen = connection.screen()
        size = screen.root.get_geometry()
        with Image.open(path) as source:
            image = ImageOps.fit(source.convert("RGB"), (size.width, size.height), method=Image.Resampling.LANCZOS)
        pixmap = screen.root.create_pixmap(size.width, size.height, 24)
        gc = pixmap.create_gc()
        rows = max(1, (connection.display.info.max_request_length * 4 - 64) // (size.width * 4))
        for y in range(0, size.height, rows):
            strip = image.crop((0, y, size.width, min(y + rows, size.height)))
            pixmap.put_image(gc, 0, y, size.width, strip.height, X.ZPixmap, 24, 0, strip.tobytes("raw", "BGRX"))
        gc.free()
        screen.root.change_attributes(background_pixmap=pixmap.id)
        for name in ("_XROOTPMAP_ID", "ESETROOT_PMAP_ID"):
            screen.root.change_property(connection.intern_atom(name), Xatom.PIXMAP, 32, [pixmap.id])
        screen.root.clear_area()
        connection.set_close_down_mode(X.RetainPermanent)
        connection.sync()
    finally:
        connection.close()


if __name__ == "__main__":
    if sys.argv[1] == "--apply":
        apply(sys.argv[2])
    else:
        save(sys.argv[1])
