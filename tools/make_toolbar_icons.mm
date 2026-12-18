// SPDX-License-Identifier: GPL-2.0-or-later
// Generates the NppDocShare toolbar icon PNGs (light + dark variants) from
// the SF Symbol "person.2.arrow.trianglehead.counterclockwise" (two people
// in a sync-circle — picked by Andrey, 2026-12-18). The glyph is cropped to
// its true alpha bounding box so it fills the canvas edge to edge (SF Symbol
// images carry generous baseline margins that made it render small in the
// toolbar). The PNGs are committed, so this runs only on a dev machine whose
// SF Symbols include the glyph.
//
// Usage: nds_icons <output-dir>     (writes docshare.png, docshare_dark.png)

#import <Cocoa/Cocoa.h>

// Renders the symbol big, then measures the glyph's true alpha bounding box
// so the final icon can be cropped free of the symbol image's own margins.
static NSBitmapImageRep * renderSymbolBitmap(NSSize canvas) {
	NSImage * symbol = [NSImage imageWithSystemSymbolName:@"person.2.arrow.trianglehead.counterclockwise"
								 accessibilityDescription:@"Peer2Peer Document Sharing"];
	if (!symbol) {
		fprintf(stderr, "SF Symbol not available on this macOS — icons NOT regenerated\n");
		exit(1);
	}
	NSImageSymbolConfiguration * cfg =
		[NSImageSymbolConfiguration configurationWithPointSize:160 weight:NSFontWeightMedium scale:NSImageSymbolScaleLarge];
	symbol = [symbol imageWithSymbolConfiguration:cfg];

	NSBitmapImageRep * rep = [[NSBitmapImageRep alloc]
		initWithBitmapDataPlanes:NULL pixelsWide:(NSInteger)canvas.width pixelsHigh:(NSInteger)canvas.height
				   bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
				  colorSpaceName:NSCalibratedRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
	NSGraphicsContext * ctx = [NSGraphicsContext graphicsContextWithBitmapImageRep:rep];
	[NSGraphicsContext saveGraphicsState];
	[NSGraphicsContext setCurrentContext:ctx];
	NSSize sz = symbol.size;
	CGFloat scale = MIN(canvas.width / sz.width, canvas.height / sz.height);
	NSRect dst = NSMakeRect((canvas.width - sz.width * scale) / 2.0,
							(canvas.height - sz.height * scale) / 2.0,
							sz.width * scale, sz.height * scale);
	[symbol drawInRect:dst fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
	[NSGraphicsContext restoreGraphicsState];
	return rep;
}

static NSRect alphaBounds(NSBitmapImageRep * rep) {
	NSInteger w = rep.pixelsWide, h = rep.pixelsHigh;
	NSInteger minX = w, minY = h, maxX = -1, maxY = -1;
	for (NSInteger y = 0; y < h; y++) {
		for (NSInteger x = 0; x < w; x++) {
			NSUInteger px[4];
			[rep getPixel:px atX:x y:y];
			if (px[3] > 8) {
				if (x < minX) minX = x;
				if (x > maxX) maxX = x;
				if (y < minY) minY = y;
				if (y > maxY) maxY = y;
			}
		}
	}
	if (maxX < 0)
		return NSZeroRect;
	// Bitmap y runs top-down; convert to the flipped-draw source rect later.
	return NSMakeRect(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

static NSImage * renderSymbol(BOOL dark) {
	// The blue of the reference screenshot; the dark variant is lighter so it
	// keeps contrast on dark toolbars.
	NSColor * tint = dark ? [NSColor colorWithSRGBRed:0.35 green:0.72 blue:1.00 alpha:1.0]
						  : [NSColor colorWithSRGBRed:0.04 green:0.52 blue:1.00 alpha:1.0];

	const CGFloat big = 256;
	NSBitmapImageRep * bigRep = renderSymbolBitmap(NSMakeSize(big, big));
	NSRect crop = alphaBounds(bigRep);
	if (NSIsEmptyRect(crop)) {
		fprintf(stderr, "symbol rendered empty\n");
		exit(1);
	}
	NSImage * bigImage = [[NSImage alloc] initWithSize:NSMakeSize(big, big)];
	[bigImage addRepresentation:bigRep];
	// getPixel y is top-down, NSImage drawing is bottom-up: flip the rect.
	NSRect srcRect = NSMakeRect(crop.origin.x, big - crop.origin.y - crop.size.height,
								crop.size.width, crop.size.height);

	const CGFloat S = 64, margin = 1;
	NSImage * out = [[NSImage alloc] initWithSize:NSMakeSize(S, S)];
	[out lockFocus];

	CGFloat scale = MIN((S - 2 * margin) / crop.size.width, (S - 2 * margin) / crop.size.height);
	NSRect dst = NSMakeRect((S - crop.size.width * scale) / 2.0,
							(S - crop.size.height * scale) / 2.0,
							crop.size.width * scale, crop.size.height * scale);
	[bigImage drawInRect:dst fromRect:srcRect operation:NSCompositingOperationSourceOver fraction:1.0];

	// Tint: recolour everything drawn so far.
	[tint set];
	NSRectFillUsingOperation(NSMakeRect(0, 0, S, S), NSCompositingOperationSourceAtop);

	[out unlockFocus];
	return out;
}

static BOOL writePNG(NSImage * image, NSString * path) {
	NSBitmapImageRep * rep = [[NSBitmapImageRep alloc] initWithData:image.TIFFRepresentation];
	NSData * png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
	return [png writeToFile:path atomically:YES];
}

int main(int argc, char ** argv) {
	@autoreleasepool {
		if (argc < 2) {
			fprintf(stderr, "usage: %s <output-dir>\n", argv[0]);
			return 1;
		}
		NSString * dir = @(argv[1]);
		[[NSFileManager defaultManager] createDirectoryAtPath:dir
								  withIntermediateDirectories:YES attributes:nil error:nil];
		BOOL ok = writePNG(renderSymbol(NO), [dir stringByAppendingPathComponent:@"docshare.png"]) &&
				  writePNG(renderSymbol(YES), [dir stringByAppendingPathComponent:@"docshare_dark.png"]);
		printf(ok ? "wrote docshare.png + docshare_dark.png\n" : "FAILED\n");
		return ok ? 0 : 1;
	}
}
