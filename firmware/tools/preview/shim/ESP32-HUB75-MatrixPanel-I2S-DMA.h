#pragma once
// HUB75 panel stand-in: no hardware, it keeps the pixels the firmware blits so
// preview.cpp can save them (tools/preview only).
#include <stdint.h>

#include <vector>

struct HUB75_I2S_CFG
{
    struct i2s_pins
    {
        int8_t r1, g1, b1, r2, g2, b2, a, b, c, d, e, lat, oe, clk;
    };
    enum clk_speed
    {
        HZ_8M = 8000000,
        HZ_16M = 16000000,
        HZ_20M = 20000000
    };
    enum shift_driver
    {
        SHIFTREG,
        FM6124,
        FM6126A,
        ICN2038S,
        MBI5124
    };

    uint16_t mx_width, mx_height, chain_length;
    i2s_pins gpio;
    bool clkphase = false;
    uint8_t latch_blanking = 1;
    clk_speed i2sspeed = HZ_8M;
    shift_driver driver = SHIFTREG;

    HUB75_I2S_CFG(uint16_t w, uint16_t h, uint16_t chain, i2s_pins pins)
        : mx_width(w), mx_height(h), chain_length(chain), gpio(pins) {}
};

class MatrixPanel_I2S_DMA
{
public:
    explicit MatrixPanel_I2S_DMA(const HUB75_I2S_CFG &cfg)
        : w_(cfg.mx_width * cfg.chain_length), h_(cfg.mx_height), fb_((size_t)w_ * h_, 0)
    {
        current_ = this;
    }
    virtual ~MatrixPanel_I2S_DMA()
    {
        if (current_ == this)
            current_ = nullptr;
    }

    bool begin() { return true; }
    void setBrightness8(uint8_t) {}
    void clearScreen() { fb_.assign(fb_.size(), 0); }
    void stopDMAoutput() { clearScreen(); }
    void drawRGBBitmap(int16_t x, int16_t y, uint16_t *bitmap, int16_t bw, int16_t bh)
    {
        for (int j = 0; j < bh; j++)
            for (int i = 0; i < bw; i++)
                if (x + i >= 0 && x + i < w_ && y + j >= 0 && y + j < h_)
                    fb_[(size_t)(y + j) * w_ + (x + i)] = bitmap[j * bw + i];
    }

    // What the preview saves: the panel that was constructed last and is still alive.
    static MatrixPanel_I2S_DMA *previewCurrent() { return current_; }
    int previewWidth() const { return w_; }
    int previewHeight() const { return h_; }
    const std::vector<uint16_t> &previewPixels() const { return fb_; }

protected:
    // Hub75Display's RestartablePanel restarts the DMA through this.
    struct Bus
    {
        void dma_transfer_start() {}
    } dma_bus;

private:
    int w_, h_;
    std::vector<uint16_t> fb_;
    static inline MatrixPanel_I2S_DMA *current_ = nullptr;
};
