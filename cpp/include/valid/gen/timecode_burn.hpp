// The time of day in the picture ("burned in"), where the operator puts it.
//
// The digits change with the wall clock, so the output engines draw them over
// the cached pictures, as the QR code. All else is part of the picture under
// them: the black box or the letters' outline, and the separators.
//
// The reader finds and times the clock from what moves around it, and reads
// the QR code. The digits move too, so they stay clear of both: a place too
// near is moved to the nearest one that is not (timecode_place). The page does
// the same while the line is dragged (tcPlace in index.html).
#pragma once

#include "valid/gen/frame.hpp"
#include "valid/gen/text.hpp"
#include "valid/gen/format.hpp"
#include "valid/timecode.hpp"

#include <array>
#include <string>
#include <vector>

namespace valid::gen {

// Where the digits must not be, in pixels, and the part of the picture they
// must be in.
struct TimecodeLimits {
    double cx = 0, cy = 0, r = 0;           // around the clock
    int qx0 = 0, qy0 = 0, qx1 = 0, qy1 = 0; // around the QR code, shown or not
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;     // the picture, less its edge markers
};
TimecodeLimits timecode_limits(int width, int height);

// The nearest place to (x, y) where a w x h box is clear of all that. x is
// rounded down to six pixels and y to two, the units the outputs draw in.
struct TimecodePlace { int x = 0, y = 0; };
TimecodePlace timecode_place(const TimecodeLimits& lim, int x, int y, int w, int h);

class TimecodeBurn {
public:
    // `line.text` is not used; its size is that of the font, as any line's.
    TimecodeBurn(const TextRenderer& tr, const TextLine& line, const VideoFormat& fmt, const TimecodeLimits& lim);

    int x() const { return x0_; }
    int y() const { return y0_; }
    int width() const { return width_; }
    int height() const { return height_; }
    // False when it is wider than the picture: nothing is drawn.
    bool fits() const { return fits_; }

    // Draws the still parts, and makes the pictures of the digits over `f`.
    void draw_on(Frame& f);
    // Coverage of the whole box with a time in it, for the page's preview.
    std::vector<float> sample() const;

    // One digit. The frame number is the one the ancillary timecode has, so
    // above 30 pictures a second two pictures show the same.
    struct Cell { int x = 0, width = 0; };       // x in the frame, in whole six-pixel groups
    const std::vector<Cell>& cells() const { return cells_; }
    // The picture of a cell with a digit in it, width x height().
    const Frame& face(std::size_t cell, int digit) const { return faces_[cell][static_cast<std::size_t>(digit)]; }
    static int digit_of(const timecode::Timecode& t, std::size_t cell);

private:
    struct Glyph { Overlay ink; int advance = 0; };
    const Glyph& glyph(char c) const;
    void put(Frame& f, char c, int cell_x, int cell_w, int frame_x) const;

    std::array<Glyph, 12> glyphs_;               // 0 to 9, ':' and ';'
    struct Place { char c; int x, width; };      // of the box
    std::vector<Place> places_;                  // a sample's characters, left to right
    std::vector<Cell> cells_;
    std::vector<std::vector<Frame>> faces_;
    int x0_ = 0, y0_ = 0, width_ = 0, height_ = 0, outline_ = 0;
    int top_ = 0;                                // row of the line box that is the box's first
    bool fits_ = true, background_ = false;
};

// The black outline of burned-in text, and its width for a text size.
Overlay outline_of(const Overlay& ov, int px);
int outline_px(double size, int height);

}  // namespace valid::gen
