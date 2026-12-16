#!/usr/bin/env python3
"""Minimal hand-made PDF fixture for Phase 5 image probing:
page text + a Form XObject (placed via cm translate at 150,250)
whose stream draws an 8x8 RGB image XObject scaled to 200x200.
Image pixel (x,y) = (x*32, y*32, 128) so raw vs rendered bitmaps
are distinguishable and orientation is observable.
"""
import pathlib

out_path = pathlib.Path(__file__).parent / "form-image.pdf"

# 8x8 RGB image data
img = bytearray()
for y in range(8):
    for x in range(8):
        img += bytes([x * 32, y * 32, 128])

content = b"BT /F1 24 Tf 72 700 Td (FormImage) Tj ET\nq 1 0 0 1 150 250 cm /Fm1 Do Q\n"
form_stream = b"q 200 0 0 200 0 0 cm /Im1 Do Q\n"

objects = []
objects.append(b"<< /Type /Catalog /Pages 2 0 R >>")  # 1
objects.append(b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>")  # 2
objects.append(
    b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
    b"/Resources << /Font << /F1 4 0 R >> /XObject << /Fm1 5 0 R >> >> "
    b"/Contents 7 0 R >>"
)  # 3
objects.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")  # 4
objects.append(
    b"<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] /Matrix [1 0 0 1 0 0] "
    b"/Resources << /XObject << /Im1 6 0 R >> >> /Length %d >>\nstream\n%s\nendstream"
    % (len(form_stream), form_stream)
)  # 5
objects.append(
    b"<< /Type /XObject /Subtype /Image /Width 8 /Height 8 "
    b"/ColorSpace /DeviceRGB /BitsPerComponent 8 /Length %d >>\nstream\n%s\nendstream"
    % (len(img), bytes(img))
)  # 6
objects.append(b"<< /Length %d >>\nstream\n%s\nendstream" % (len(content), content))  # 7

pdf = bytearray(b"%PDF-1.4\n")
offsets = []
for i, body in enumerate(objects, start=1):
    offsets.append(len(pdf))
    pdf += b"%d 0 obj\n%s\nendobj\n" % (i, body)
xref_pos = len(pdf)
n = len(objects) + 1
pdf += b"xref\n0 %d\n" % n
pdf += b"0000000000 65535 f \n"
for off in offsets:
    pdf += b"%010d 00000 n \n" % off
pdf += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (n, xref_pos)

out_path.write_bytes(bytes(pdf))
print(f"wrote {out_path} ({len(pdf)} bytes)")
