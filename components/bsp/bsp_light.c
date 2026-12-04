#include "bsp_light.h"

enum { PIXEL_WEIGHT = 200 };

static unsigned minimum(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

static unsigned arc_overlap(unsigned radius, unsigned distance)
{
    const unsigned reach = radius + PIXEL_WEIGHT / 2;
    return reach > distance ? minimum(reach - distance, minimum(2 * radius, PIXEL_WEIGHT)) : 0;
}

static unsigned ring_weight(unsigned index, unsigned count, unsigned origin, unsigned halo)
{
    // Fold two opposite arcs into one period. Work in units of half a pixel's width.
    const unsigned period = count * PIXEL_WEIGHT / 2;
    const unsigned offset = ((index + count - origin % count) * PIXEL_WEIGHT) % period;
    const unsigned near = minimum(offset, period - offset);
    const unsigned radius = period * halo / 200;
    return minimum(arc_overlap(radius, near) + arc_overlap(radius, period - near), PIXEL_WEIGHT);
}

static unsigned grid_weight(unsigned index, unsigned halo)
{
    // In both row-major and serpentine order, 4 is the center and odd indices are sides.
    const unsigned start = index == 4 ? 0 : (index % 2 ? 30 : 60);
    const unsigned end = index == 4 ? 30 : (index % 2 ? 75 : 100);
    if (halo <= start) {
        return 0;
    }
    return minimum((halo - start) * PIXEL_WEIGHT / (end - start), PIXEL_WEIGHT);
}

static uint8_t channel_level(uint8_t color, uint8_t brightness, unsigned weight)
{
    const unsigned denominator = 100 * PIXEL_WEIGHT;
    return (uint8_t)(((unsigned)color * brightness * weight + denominator / 2) / denominator);
}

void bsp_light_render(const bsp_outputs_t *output, bsp_light_layout_t layout, unsigned ring_origin,
                      unsigned count, toy_ws2812_pixel_t *pixels)
{
    for (unsigned i = 0; i < count; ++i) {
        unsigned weight = PIXEL_WEIGHT;
        if (layout == BSP_LIGHT_RING && count >= 3) {
            weight = ring_weight(i, count, ring_origin, output->halo);
        } else if (layout == BSP_LIGHT_GRID && count == 9) {
            weight = grid_weight(i, output->halo);
        }
        pixels[i] = (toy_ws2812_pixel_t) {
            .red = channel_level(output->red, output->brightness, weight),
            .green = channel_level(output->green, output->brightness, weight),
            .blue = channel_level(output->blue, output->brightness, weight),
        };
    }
}
