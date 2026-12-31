// Draw the film's labels and curves in a CPU bitmap. Coordinates start at the top left.
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

static int width, height;
static CGContextRef canvas;
static std::vector<unsigned char> pixels, saved, yuv;

static void colour(unsigned rgb) {
    auto r = (rgb >> 16) / 255., g = ((rgb >> 8) & 255) / 255., b = (rgb & 255) / 255.;
    CGContextSetRGBFillColor(canvas, r, g, b, 1);
    CGContextSetRGBStrokeColor(canvas, r, g, b, 1);
}

// A restricted worker may have no access to the Mac fonts. Draw simple capitals
// from pairs of coordinates in that case. Spaces start a new stroke.
static void lettering(double x, double y, double size, double limit, double align, const std::string &value) {
    static const std::string keys = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ.-/:+";
    static const char *shapes[] = {
        "021050626758180702", "023039 0959", "01105061630969",
        "006034546567581908", "400666 5059", "60000343546567581908",
        "5010030819596865541405", "006019", "14546361501001031405081959686554", "1959686150100103145463",
        "093069 1555", "09005061625303045465675809", "6150100108195968",
        "09004062674909", "60000969 0454", "600009 0454", "61501001081959686434",
        "0009 6069 0464", "0060 3039 0969", "6067591907", "0009 6006 2469", "000969",
        "0900356069", "09006960", "011050616859190801", "09005061635404",
        "011050616859190801 3669", "09005061635404 3469", "615010010314546567581908",
        "0060 3039", "000819596860", "003960", "0019345960", "0069 0960", "003560 3539", "00600969",
        "3839", "0464", "0960", "3132 3738", "0464 3137"
    };
    std::string letters;
    for (unsigned char c : value) {
        if (c < 128) letters += char(std::toupper(c));
        else if (c >= 192) letters += '-';
    }
    double unit = std::min(size / 13, limit / (9 * letters.size() + 1));
    x -= align * (letters.size() * 9 - 2.) * unit;
    CGContextSetLineWidth(canvas, 1.55 * unit);
    CGContextSetLineJoin(canvas, kCGLineJoinRound);
    for (auto c : letters) {
        auto index = keys.find(c);
        if (index != std::string::npos) {
            std::istringstream paths(shapes[index]);
            std::string path;
            while (paths >> path) {
                for (size_t i = 0; i + 1 < path.size(); i += 2) {
                    double px = x + (path[i]-'0') * unit, py = height-y + ('9'-path[i+1]) * unit;
                    if (!i) CGContextMoveToPoint(canvas, px, py);
                    else CGContextAddLineToPoint(canvas, px, py);
                }
                CGContextStrokePath(canvas);
            }
        }
        x += 9 * unit;
    }
}

static void text(double x, double y, double size, double limit, double align, const std::string &value) {
    auto s = CFStringCreateWithCString(nullptr, value.c_str(), kCFStringEncodingUTF8);
    auto font = CTFontCreateUIFontForLanguage(kCTFontUIFontEmphasizedSystem, size, nullptr);
    UniChar letters[] = {'A','B'};
    CGGlyph glyphs[2];
    auto name = font ? CTFontCopyPostScriptName(font) : nullptr;
    bool missing = !name || CFStringFind(name, CFSTR("LastResort"), 0).location != kCFNotFound
                   || !CTFontGetGlyphsForCharacters(font, letters, glyphs, 2) || glyphs[0] == glyphs[1];
    if (name) CFRelease(name);
    if (missing) {
        lettering(x, y, size, limit, align, value);
        if (font) CFRelease(font);
        CFRelease(s);
        return;
    }
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void *values[] = {font, kCFBooleanTrue};
    auto style = CFDictionaryCreate(nullptr, keys, values, 2, nullptr, nullptr);
    auto string = CFAttributedStringCreate(nullptr, s, style);
    auto line = CTLineCreateWithAttributedString(string);
    double length = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
    double scale = length > limit ? limit / length : 1;
    CGContextSetTextMatrix(canvas, CGAffineTransformMakeScale(scale, scale));
    CGContextSetTextPosition(canvas, x - align * length * scale, height - y);
    CTLineDraw(line, canvas);
    CFRelease(line);
    CFRelease(string);
    CFRelease(style);
    CFRelease(font);
    CFRelease(s);
}

// Limited-range BT.709. Average each 2 by 2 block for the two colour planes.
static bool sendPicture() {
    CGContextFlush(canvas);
    int n = width * height;
    yuv.resize(n * 3 / 2);
    for (int y = 0; y < height; y += 2) {
        for (int x = 0; x < width; x += 2) {
            int r = 0, g = 0, b = 0;
            for (int k : {0, 1, width, width + 1}) {
                int i = y * width + x + k;
                const auto *p = &pixels[4 * i];
                yuv[i] = 16 + ((187 * p[0] + 629 * p[1] + 63 * p[2] + 512) >> 10);
                r += p[0]; g += p[1]; b += p[2];
            }
            int j = (y / 2) * (width / 2) + x / 2;
            yuv[n + j] = 128 + ((-103*r - 347*g + 450*b + 2048) >> 12);
            yuv[n + n/4 + j] = 128 + ((450*r - 409*g - 41*b + 2048) >> 12);
        }
    }
    return fwrite(yuv.data(), 1, yuv.size(), stdout) == yuv.size() && fflush(stdout) == 0;
}

int main() {
    std::string command;
    while (std::getline(std::cin, command)) {
        std::istringstream in(command);
        std::string op;
        in >> op;
        if (op == "size") {
            if (canvas) CGContextRelease(canvas);
            in >> width >> height;
            if (!in || width <= 0 || height <= 0 || width > 3840 || height > 1080) return 1;
            pixels.resize(width * height * 4);
            auto rgb = CGColorSpaceCreateDeviceRGB();
            canvas = CGBitmapContextCreate(pixels.data(), width, height, 8, width * 4, rgb,
                                            kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big);
            CGColorSpaceRelease(rgb);
            if (!canvas) return 1;
            CGContextSetLineCap(canvas, kCGLineCapRound);
            saved.clear();
        } else if (!canvas) return 1;
        else if (op == "save") {
            CGContextFlush(canvas);
            saved = pixels;
        } else if (op == "restore" && saved.size() == pixels.size()) {
            std::copy(saved.begin(), saved.end(), pixels.begin());
        } else if (op == "show") {
            if (!sendPicture()) return 1;
        } else {
            unsigned rgb;
            double x, y, a, b, c;
            if (!(in >> std::hex >> rgb >> std::dec >> x >> y >> a >> b)) return 1;
            colour(rgb);
            if (op == "rect") CGContextFillRect(canvas, CGRectMake(x, height-y-b, a, b));
            else if (op == "dot") CGContextFillEllipseInRect(canvas, CGRectMake(x-a, height-y-a, a*2, a*2));
            else if (op == "line" && in >> c) {
                CGContextSetLineWidth(canvas, c);
                CGContextMoveToPoint(canvas, x, height-y);
                CGContextAddLineToPoint(canvas, a, height-b);
                CGContextStrokePath(canvas);
            } else if (op == "text" && in >> c) {
                std::string value;
                std::getline(in >> std::ws, value);
                text(x, y, a, b, c, value);
            } else return 1;
        }
    }
    if (canvas) CGContextRelease(canvas);
    return 0;
}
