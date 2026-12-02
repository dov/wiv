# NEWS

## Changes since v0.1.3 (version 0.1.4)

### Large files
- Huge images are displayed through a tiled CPU/GPU path.
- Very large PNGs load (the stb_image size cap was raised).
- Indexed-colour PNGs keep their palette indices and are expanded through a GPU palette lookup, which saves memory.
- The old image stays on screen under a wait cursor while a replacement loads.

### Windows and display
- The MSVC build is fixed (new `windows-debug` preset), the MinGW build includes GDCM so the installer has the DICOM plugin, and file drops work on the embedded Vulkan window.
- File > Export shows a Save Options dialog: JPEG quality and progressive, WebP quality or lossless, PNG compression, TIFF compression. Export can also write QOI.
- QOI images can be opened.
- View > Apply Embedded ICC Profile (on by default) converts JPEG, PNG, TIFF and WebP photos with a Display P3, Adobe RGB or other RGB profile to sRGB.
- File > New Window (Ctrl+N) and Duplicate Window (Ctrl+D) start another wiv; the duplicate opens the current file.
- Contrast panel: a Log scale checkbox lifts dark detail; it is remembered per file.

### Viewer
- SVG: bounding-box gradients, round-capped strokes and zoom-scaled stroke width are fixed; SVG content stays visible when Show Marks is off, and image-only SVGs get a backdrop.
- The margin color around the image also shows around SVGs: the transparency backdrop is drawn over the SVG canvas only, like a raster image.
- View > Background submenu: "Inside Image (Transparency)" and "Outside Image (Margin)" (Automatic, White, Black or Custom, sharing the Preferences margin color).
- The Image Info "Sample type" row describes what the file stores, e.g. "8-bit RGB", "2-bit with color table", "16-bit grayscale" or "32-bit floating-point grayscale"; it is omitted for other formats held as plain RGBA8.
- Balloon tooltips pick from a 7x7 neighbourhood so small marks are easy to hit, and pop down when the cursor leaves or the window loses focus.
- Mark Browser: folding a node folds its whole subtree.
- Transparency is preserved in PNG output.
- View > Low Contrast (`D`) dims any image, colour or gray, so overlaid marks and contours stand out; it is remembered between sessions and adds to a file's own `$low_contrast`.
- The Image Info dock shows the full metadata of scientific files: every DICOM tag (named, grouped, with sequences, UID names and character-set decoding), the NIfTI-1 header with its orientation, every FITS header card, the `.npy` header, and the attributes of HDF5 datasets and netCDF variables. Combined with the filter box, a long header is easy to search.
- The Image Info dock has a filter box: type part of a key or value (or a section name such as EXIF) to narrow long property lists.
- File > Save Raw Data... (Ctrl+Shift+S) writes the original 8/16-bit or float samples of grayscale, FITS, DICOM, HDF5, netCDF, NIfTI and `.npy` images as TIFF or `.npy`, either the current slice or the whole volume.
- Edit > Copy View as Image (Ctrl+Alt+C) puts the rendered view on the clipboard, and Edit > Paste (Ctrl+V) opens copied files, pasted paths or a clipboard image such as a screenshot.
- Wheel zoom uses giv's steps: 1.4x per notch, 1.1x with Shift (finer) and 2x with Ctrl.
- Every checkable menu item (View options, dock toggles, Loop Animation) says "<Name>: on/off" in the status bar when toggled.
- Force Opaque no longer turns fully transparent marks, lines and fills visible.
- The Mark Browser is compact: narrow indentation with larger expand triangles, and columns fitted to their contents (Path fills any spare width).
- The Mark Browser pops down when the loaded file has no marks (plain images and SVGs).
- Holding the arrow key no longer flickers: a newly loaded file is drawn only once its view is fitted, not for one frame under the previous file's zoom and pan.

## Changes since v0.1.2 (version 0.1.3)

### Large files
- Big netCDF-4 variables are read on all cores and the host min/max scan is threaded, so a
  470-megapixel float32 image opens in about a second.
- Plugin buffers are taken over without copying, and very large raw-sample images skip the RGBA
  preview.
- The histogram and auto-contrast range are computed in one multithreaded pass on the decode
  worker, so the GUI stays responsive while a huge image loads.
- The loading splash is shown for any decode that takes over 200 ms (command line and File > Open),
  including "Uploading to GPU..." during the final upload.
- `[perf]` timings are logged for image loads.

### Viewer
- The SVG transparency backdrop fills the whole canvas, not just the content bounds.
- Shift+B cycles Checkerboard, White and Black only (Theme and Preferences colors stay in the
  menu) and shows a status message on every change.
- Shift+wheel steps 10 images instead of 1 when the wheel navigates.

### Documentation
- netCDF is listed with the other scientific formats throughout the README and docs; new
  "Hundreds of megapixels" section with an animated demo and two new gallery images.
- New `tools/record_nc_demo.py` records that demo with a real mouse (xdotool and ffmpeg).

## Changes since v0.1.1 (version 0.1.2)

### Viewer
- Transparent images and SVGs are shown on a checkerboard that follows the theme's brightness,
  instead of a fixed white canvas. View > Transparency Background chooses between the
  checkerboard, the theme color, the Preferences color, white and black (Shift+B cycles them).
  `.giv` files keep giv's convention (Preferences color, white by default, or `$background`).
- New splash/loading page, a margin color preference, an SVG backdrop fix and a Docks menu.
- Files with no remembered view are fitted when Auto Fit is off.
- The version and commit id are logged at startup; wiv exits cleanly when Qt can't reach a display.

### Thumbnails
- New thumbnail context-menu item that applies the current contrast and colormap to all files of
  the same type.

### Build
- Fix plugins not finding their bundled libraries in the AppImage.

## Changes since v0.1.0 (version 0.1.1)

### Thumbnails
- Thumbnail decoding is now prioritized by what is on screen: the thumbnails exposed by the
  strip's horizontal scrollbar are decoded first (nearest the middle of the view), followed by a
  half-viewport margin on each side. Decodes queued for thumbnails that have scrolled out of
  range are dropped, and running ones that haven't started loading are cancelled.
- Decoding runs on a dedicated pool of up to 8 worker threads.
- Faster, better downsampling: thumbnails are reduced with an exact area average (alpha-aware),
  about 3x faster than before. It uses Google Highway, which picks the best instruction set at
  run time on each machine (SSE2/SSE4/AVX2/AVX-512 on x86, NEON on ARM). The strip's squares
  are scaled the same way, which removes aliasing.
- Faster windowing of FITS / 16-bit images when generating thumbnails.
- Thumbnails are regenerated once on first visit to a folder (cache format v8).
- New thumbnail refresh button; the strip's thumbnails are centered when they don't fill its width.

### Viewer
- Histogram: log y-zoom, cursor marker, percentile auto contrast and gamma.
- The remembered view and the Auto Fit setting are kept across restarts.
- Left-drag pans by default.
- Fix cropped export; wiv asks what to save when an image is displayed.
- SVG mark sprites are hoverable and show the owner's balloon.

### Formats
- New netCDF image plugin.

### Build
- New dependency: Google Highway (`highway` in vcpkg; fetched automatically if not installed).
