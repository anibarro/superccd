#include "F200ExrRaw.h"
#include "AmazeDemosaic.h"
#include "ParallelProcessing.h"
#include "SceneRender.h"
#include "SrMerge.h"

#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QElapsedTimer>
#include <QImageReader>
#include <QRegularExpression>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QSaveFile>
#include <QtEndian>

#include <algorithm>
#include <tuple>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>

namespace superccd::f200exr {
namespace {

// Stage timing, printed to stderr when F200EXR_TIMING is set.
struct StageTimer {
    QElapsedTimer clock;
    bool enabled = qEnvironmentVariableIsSet("F200EXR_TIMING");
    StageTimer() { clock.start(); }
    void mark(const char *stage)
    {
        if (enabled) {
            std::fprintf(stderr, "  [timing] %-34s %6lld ms\n", stage, static_cast<long long>(clock.restart()));
        }
    }
};

#include "S200ExrCfaHeader.inc"

// ---------------------------------------------------------------------------
// EXIF

struct TiffReader {
    const uint8_t *data = nullptr;
    size_t size = 0;
    bool littleEndian = true;

    bool in(size_t offset, size_t length) const
    {
        return offset <= size && length <= size - offset;
    }
    uint16_t u16(size_t offset) const
    {
        if (!in(offset, 2)) {
            return 0;
        }
        return littleEndian ? qFromLittleEndian<quint16>(data + offset)
                            : qFromBigEndian<quint16>(data + offset);
    }
    uint32_t u32(size_t offset) const
    {
        if (!in(offset, 4)) {
            return 0;
        }
        return littleEndian ? qFromLittleEndian<quint32>(data + offset)
                            : qFromBigEndian<quint32>(data + offset);
    }
};

struct IfdEntry {
    uint16_t tag = 0;
    uint16_t type = 0;
    uint32_t count = 0;
    size_t valueOffset = 0; // Absolute offset of the value inside the TIFF block
};

size_t typeSize(uint16_t type)
{
    switch (type) {
    case 1: case 2: case 6: case 7: return 1;
    case 3: case 8: return 2;
    case 4: case 9: case 11: return 4;
    case 5: case 10: case 12: return 8;
    default: return 0;
    }
}

std::vector<IfdEntry> readIfd(const TiffReader &tiff, size_t ifdOffset)
{
    std::vector<IfdEntry> entries;
    if (!tiff.in(ifdOffset, 2)) {
        return entries;
    }
    const uint16_t count = tiff.u16(ifdOffset);
    if (count > 512 || !tiff.in(ifdOffset + 2, static_cast<size_t>(count) * 12)) {
        return entries;
    }
    for (uint16_t i = 0; i < count; ++i) {
        const size_t at = ifdOffset + 2 + static_cast<size_t>(i) * 12;
        IfdEntry entry;
        entry.tag = tiff.u16(at);
        entry.type = tiff.u16(at + 2);
        entry.count = tiff.u32(at + 4);
        const size_t bytes = typeSize(entry.type) * entry.count;
        entry.valueOffset = bytes <= 4 ? at + 8 : tiff.u32(at + 8);
        if (typeSize(entry.type) == 0 || !tiff.in(entry.valueOffset, bytes)) {
            continue;
        }
        entries.push_back(entry);
    }
    return entries;
}

QString asciiValue(const TiffReader &tiff, const IfdEntry &entry)
{
    if (entry.type != 2) {
        return QString();
    }
    const char *text = reinterpret_cast<const char *>(tiff.data + entry.valueOffset);
    const size_t length = strnlen(text, entry.count);
    return QString::fromLatin1(text, static_cast<qsizetype>(length)).trimmed();
}

double numberValue(const TiffReader &tiff, const IfdEntry &entry)
{
    switch (entry.type) {
    case 3:
        return tiff.u16(entry.valueOffset);
    case 4:
        return tiff.u32(entry.valueOffset);
    case 8:
        return static_cast<int16_t>(tiff.u16(entry.valueOffset));
    case 9:
        return static_cast<int32_t>(tiff.u32(entry.valueOffset));
    case 5: {
        const double denominator = tiff.u32(entry.valueOffset + 4);
        return denominator != 0.0 ? tiff.u32(entry.valueOffset) / denominator : 0.0;
    }
    case 10: {
        const double denominator = static_cast<int32_t>(tiff.u32(entry.valueOffset + 4));
        return denominator != 0.0
            ? static_cast<int32_t>(tiff.u32(entry.valueOffset)) / denominator
            : 0.0;
    }
    default:
        return 0.0;
    }
}

// Locates the TIFF block of the EXIF APP1 segment. Returns its offset in the
// file and its length, or false.
bool findExifTiff(const QByteArray &jpeg, qsizetype &tiffOffset, qsizetype &tiffLength)
{
    const auto *bytes = reinterpret_cast<const uint8_t *>(jpeg.constData());
    const qsizetype size = jpeg.size();
    if (size < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) {
        return false;
    }
    qsizetype pos = 2;
    while (pos + 4 <= size) {
        if (bytes[pos] != 0xFF) {
            return false;
        }
        const uint8_t marker = bytes[pos + 1];
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            pos += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) {
            return false; // Image data reached without an EXIF segment
        }
        const qsizetype length = qFromBigEndian<quint16>(bytes + pos + 2);
        if (length < 2 || pos + 2 + length > size) {
            return false;
        }
        if (marker == 0xE1 && length >= 8 && std::memcmp(bytes + pos + 4, "Exif\0\0", 6) == 0) {
            tiffOffset = pos + 10;
            tiffLength = length - 8;
            return true;
        }
        pos += 2 + length;
    }
    return false;
}

bool openTiff(const QByteArray &jpeg, TiffReader &tiff, qsizetype &tiffOffset)
{
    qsizetype tiffLength = 0;
    if (!findExifTiff(jpeg, tiffOffset, tiffLength) || tiffLength < 8) {
        return false;
    }
    tiff.data = reinterpret_cast<const uint8_t *>(jpeg.constData()) + tiffOffset;
    tiff.size = static_cast<size_t>(tiffLength);
    if (std::memcmp(tiff.data, "II", 2) == 0) {
        tiff.littleEndian = true;
    } else if (std::memcmp(tiff.data, "MM", 2) == 0) {
        tiff.littleEndian = false;
    } else {
        return false;
    }
    return tiff.u16(2) == 42;
}

int flipFromOrientation(int orientation)
{
    switch (orientation) {
    case 3: return 3;
    case 6: return 6;
    case 8: return 5;
    default: return 0;
    }
}

// ---------------------------------------------------------------------------
// Matching the raw to the camera JPEG

double srgbDecode(double encoded)
{
    return encoded <= 0.04045 ? encoded / 12.92
                              : std::pow((encoded + 0.055) / 1.055, 2.4);
}

double median(std::vector<double> values)
{
    if (values.empty()) {
        return 0.0;
    }
    const size_t middle = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(middle), values.end());
    return values[middle];
}

// Half-size camera RGB of the image area, black subtracted, 1.0 = white.
void halfSizeRgb(const Capture &capture, std::vector<float> &rgb, int &width, int &height)
{
    width = kCfaWidth / 2;
    height = kCfaHeight / 2;
    rgb.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 3, 0.0f);
    const auto sample = [&](int row, int col) {
        const int y = kCfaTop + row;
        const int x = kCfaLeft + col;
        const double black = capture.black[static_cast<size_t>((y & 1) * 2 + (x & 1))];
        const double value = capture.samples[static_cast<size_t>(y) * kDumpWidth + static_cast<size_t>(x)];
        return static_cast<float>((value - black) / (kWhiteLevel - black));
    };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float *pixel = rgb.data() + (static_cast<size_t>(y) * width + x) * 3;
            // GBRG: G B on even rows, R G on odd rows.
            pixel[0] = sample(2 * y + 1, 2 * x);
            pixel[1] = 0.5f * (sample(2 * y, 2 * x) + sample(2 * y + 1, 2 * x + 1));
            pixel[2] = sample(2 * y, 2 * x + 1);
        }
    }
}

struct BlockStats {
    float raw[3];
    float rawMax;
    float jpg[3];
    float jpgSpread; // Mean standard deviation of the JPEG channels
};

// Compares raw and JPEG over blocks of the half-size raw. The camera JPEG covers
// almost exactly the raw image area, so a centered fit is close enough when
// blocks are large: framing differs by at most about 1.5%.
std::vector<BlockStats> compareBlocks(const std::vector<float> &rgb,
                                      int width,
                                      int height,
                                      const QImage &jpegScaled)
{
    constexpr int kBlock = 16;
    std::vector<BlockStats> blocks;
    const QImage jpeg = jpegScaled.convertToFormat(QImage::Format_RGB888);
    if (jpeg.width() != width) {
        return blocks;
    }
    const int rawOffset = std::max(0, (height - jpeg.height()) / 2);
    const int jpgOffset = std::max(0, (jpeg.height() - height) / 2);
    const int rows = std::min(height - rawOffset, jpeg.height() - jpgOffset);

    for (int by = 0; by + kBlock <= rows; by += kBlock) {
        for (int bx = 0; bx + kBlock <= width; bx += kBlock) {
            double raw[3] = {0, 0, 0};
            double jpg[3] = {0, 0, 0};
            double jpgSquares[3] = {0, 0, 0};
            float rawMax = 0.0f;
            for (int y = 0; y < kBlock; ++y) {
                const float *rawRow = rgb.data() +
                    (static_cast<size_t>(rawOffset + by + y) * width + bx) * 3;
                const uchar *jpgRow = jpeg.constScanLine(jpgOffset + by + y) + bx * 3;
                for (int x = 0; x < kBlock; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const float value = rawRow[x * 3 + c];
                        raw[c] += value;
                        rawMax = std::max(rawMax, value);
                        const double code = jpgRow[x * 3 + c] / 255.0;
                        jpg[c] += code;
                        jpgSquares[c] += code * code;
                    }
                }
            }
            constexpr double n = kBlock * kBlock;
            BlockStats block {};
            double spread = 0.0;
            for (int c = 0; c < 3; ++c) {
                block.raw[c] = static_cast<float>(raw[c] / n);
                block.jpg[c] = static_cast<float>(jpg[c] / n);
                spread += std::sqrt(std::max(0.0, jpgSquares[c] / n - (jpg[c] / n) * (jpg[c] / n)));
            }
            block.rawMax = rawMax;
            block.jpgSpread = static_cast<float>(spread / 3.0);
            blocks.push_back(block);
        }
    }
    return blocks;
}

double logLumaCorrelation(const std::vector<BlockStats> &blocks)
{
    double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
    size_t n = 0;
    for (const BlockStats &block : blocks) {
        const double raw = block.raw[0] + block.raw[1] + block.raw[2];
        const double jpg = srgbDecode(block.jpg[0]) + srgbDecode(block.jpg[1]) + srgbDecode(block.jpg[2]);
        if (raw <= 1e-4 || jpg <= 1e-4) {
            continue;
        }
        const double x = std::log(raw);
        const double y = std::log(jpg);
        sx += x; sy += y; sxx += x * x; syy += y * y; sxy += x * y;
        ++n;
    }
    if (n < 16) {
        return -1.0;
    }
    const double cov = sxy / n - (sx / n) * (sy / n);
    const double vx = sxx / n - (sx / n) * (sx / n);
    const double vy = syy / n - (sy / n) * (sy / n);
    return vx > 0 && vy > 0 ? cov / std::sqrt(vx * vy) : -1.0;
}

// Scene level the app shows as middle gray, and the slope of its tone curve.
// Mirrors the constants in SceneRender.cpp.
constexpr double kSceneGrayLog2 = -2.69;
constexpr double kDisplayGrayLog2 = -2.4739;
constexpr double kToneSlope = 1.33;

// White balance and exposure from the camera JPEG when it shows nothing as
// neutral (under warm artificial light the camera keeps a strong cast: the
// whitest surfaces of a kitchen under LED light came out 0.84 / 0.65 / 0.42).
// The JPEG colors of its least colored flat areas (the white and gray things of
// the scene) are taken back through the app's own rendering, which raises
// saturation with a tone curve on each channel and an Oklab chroma boost, to the
// scene colors that would show as them. The multipliers and exposure are the
// ones that give those colors from the raw.
void matchRenderedColor(Capture &capture, const std::vector<BlockStats> &blocks)
{
    struct Sample {
        double raw[3];
        double target[3]; // Log of the scene color the JPEG asks for (linear Rec.709)
        double cast;
    };
    std::vector<Sample> samples;
    for (const BlockStats &block : blocks) {
        const float high = std::max({block.jpg[0], block.jpg[1], block.jpg[2]});
        const float low = std::min({block.jpg[0], block.jpg[1], block.jpg[2]});
        const float level = (block.jpg[0] + block.jpg[1] + block.jpg[2]) / 3.0f;
        if (low < 0.04f || high > 0.92f || level < 0.12f || block.jpgSpread > 0.06f + 0.1f * level ||
            block.rawMax >= 0.95f || std::min({block.raw[0], block.raw[1], block.raw[2]}) <= 0.002f) {
            continue;
        }
        Sample sample {};
        sample.cast = (high - low) / high;
        for (int c = 0; c < 3; ++c) {
            sample.raw[c] = block.raw[c];
        }
        samples.push_back(sample);
        samples.back().target[0] = block.jpg[0]; // Display codes for now
        samples.back().target[1] = block.jpg[1];
        samples.back().target[2] = block.jpg[2];
    }
    if (samples.size() < 30) {
        return;
    }
    std::sort(samples.begin(), samples.end(), [](const Sample &a, const Sample &b) { return a.cast < b.cast; });
    samples.resize(std::max<size_t>(20, samples.size() / 3));
    std::vector<Sample> usable;
    for (Sample sample : samples) {
        const std::array<double, 3> scene = superccd::sceneFromDisplay(
            {srgbDecode(sample.target[0]), srgbDecode(sample.target[1]), srgbDecode(sample.target[2])});
        if (scene[0] <= 0.0 || scene[1] <= 0.0 || scene[2] <= 0.0) {
            continue;
        }
        for (int c = 0; c < 3; ++c) {
            sample.target[c] = std::log(scene[static_cast<size_t>(c)]);
        }
        usable.push_back(sample);
    }
    if (usable.size() < 20) {
        return;
    }

    const std::array<double, 9> m = superccd::rec709FromBalancedCamera(kS200ExrColorMatrix);
    std::vector<double> residuals;
    // For given multipliers: the exposure (log) that fits best, and the misfit.
    const auto evaluate = [&](double logRed, double logBlue, double &logExposure) {
        const double gain[3] = {std::exp(logRed), 1.0, std::exp(logBlue)};
        residuals.clear();
        std::vector<std::array<double, 3>> predicted(usable.size());
        for (size_t k = 0; k < usable.size(); ++k) {
            const double balanced[3] = {usable[k].raw[0] * gain[0], usable[k].raw[1], usable[k].raw[2] * gain[2]};
            for (int r = 0; r < 3; ++r) {
                const double v = m[r * 3] * balanced[0] + m[r * 3 + 1] * balanced[1] + m[r * 3 + 2] * balanced[2];
                predicted[k][static_cast<size_t>(r)] = v > 1e-6 ? std::log(v) : std::log(1e-6);
                residuals.push_back(usable[k].target[r] - predicted[k][static_cast<size_t>(r)]);
            }
        }
        logExposure = median(residuals);
        double total = 0.0;
        for (size_t k = 0; k < usable.size(); ++k) {
            double e = 0.0;
            for (int c = 0; c < 3; ++c) {
                const double d = usable[k].target[c] - predicted[k][static_cast<size_t>(c)] - logExposure;
                e += d * d;
            }
            total += std::min(e, 0.5);
        }
        return total;
    };
    double bestRed = 0.0;
    double bestBlue = 0.0;
    double best = std::numeric_limits<double>::max();
    double step = (std::log(6.0) - std::log(0.4)) / 40.0;
    double lowRed = std::log(0.4);
    double lowBlue = std::log(0.4);
    for (int pass = 0; pass < 3; ++pass) {
        for (int i = 0; i <= 40; ++i) {
            for (int j = 0; j <= 40; ++j) {
                double unused = 0.0;
                const double c = evaluate(lowRed + i * step, lowBlue + j * step, unused);
                if (c < best) {
                    best = c;
                    bestRed = lowRed + i * step;
                    bestBlue = lowBlue + j * step;
                }
            }
        }
        lowRed = bestRed - 2.0 * step;
        lowBlue = bestBlue - 2.0 * step;
        step /= 10.0;
    }
    double logExposure = 0.0;
    evaluate(bestRed, bestBlue, logExposure);
    capture.neutral = {std::exp(-bestRed), 1.0, std::exp(-bestBlue)};
    capture.neutralFromJpeg = true;
    capture.baselineEv = std::clamp(logExposure / std::log(2.0), -2.0, 4.0);
    capture.baselineFromJpeg = true;
    capture.matchedBlocks = static_cast<int>(usable.size());
}

void matchJpeg(Capture &capture, const QImage &jpegScaled)
{
    std::vector<float> rgb;
    int width = 0;
    int height = 0;
    halfSizeRgb(capture, rgb, width, height);

    // A portrait JPEG holds pixels that were rotated in camera; turn it back to
    // whichever landscape orientation fits the raw.
    std::vector<BlockStats> blocks;
    if (jpegScaled.height() > jpegScaled.width()) {
        double bestCorrelation = -2.0;
        for (int angle : {90, 270}) {
            const QImage turned = jpegScaled.transformed(QTransform().rotate(angle))
                                      .scaledToWidth(width, Qt::SmoothTransformation);
            std::vector<BlockStats> candidate = compareBlocks(rgb, width, height, turned);
            const double correlation = logLumaCorrelation(candidate);
            if (correlation > bestCorrelation) {
                bestCorrelation = correlation;
                blocks = std::move(candidate);
            }
        }
    } else {
        blocks = compareBlocks(rgb, width, height,
                               jpegScaled.width() == width
                                   ? jpegScaled
                                   : jpegScaled.scaledToWidth(width, Qt::SmoothTransformation));
    }
    if (logLumaCorrelation(blocks) < 0.6) {
        return; // Not the same picture, or too little structure to tell
    }

    // Blocks the camera rendered as flat and neutral are camera neutral in the raw.
    std::vector<double> redRatios;
    std::vector<double> blueRatios;
    std::vector<const BlockStats *> neutralBlocks;
    for (const BlockStats &block : blocks) {
        const float high = std::max({block.jpg[0], block.jpg[1], block.jpg[2]});
        const float low = std::min({block.jpg[0], block.jpg[1], block.jpg[2]});
        const float level = (block.jpg[0] + block.jpg[1] + block.jpg[2]) / 3.0f;
        const bool neutral = low > 0.1f && high < 0.9f &&
            (high - low) < 0.08f * high + 0.01f &&
            block.jpgSpread < 0.06f + 0.1f * level &&
            block.rawMax < 0.95f &&
            std::min({block.raw[0], block.raw[1], block.raw[2]}) > 0.002f;
        if (!neutral) {
            continue;
        }
        redRatios.push_back(block.raw[0] / block.raw[1]);
        blueRatios.push_back(block.raw[2] / block.raw[1]);
        neutralBlocks.push_back(&block);
    }
    capture.matchedBlocks = static_cast<int>(neutralBlocks.size());
    if (neutralBlocks.size() < 12) {
        // Nothing rendered neutral: under warm artificial light the camera keeps
        // a strong cast (the whitest surfaces of a kitchen under LED light came
        // out 0.84 / 0.65 / 0.42). Take the balance that makes the app render
        // the JPEG's color instead.
        matchRenderedColor(capture, blocks);
        return;
    }
    if (neutralBlocks.size() >= 12) {
        const double red = median(redRatios);
        const double blue = median(blueRatios);
        if (red > 0.1 && red < 4.0 && blue > 0.1 && blue < 4.0) {
            capture.neutral = {red, 1.0, blue};
            capture.neutralFromJpeg = true;
        }
    }

    // Exposure: invert the app's tone curve on the JPEG level of neutral blocks to
    // find the scene level the camera meant, and compare it with the raw green.
    for (const auto &range : {std::pair<float, float>{0.2f, 0.6f}, std::pair<float, float>{0.08f, 0.75f}}) {
        std::vector<double> offsets;
        for (const BlockStats *block : neutralBlocks) {
            const float level = (block->jpg[0] + block->jpg[1] + block->jpg[2]) / 3.0f;
            if (level < range.first || level > range.second || block->raw[1] <= 1e-4f) {
                continue;
            }
            const double display = std::log2(srgbDecode(level));
            const double scene = kSceneGrayLog2 + (display - kDisplayGrayLog2) / kToneSlope;
            offsets.push_back(scene - std::log2(block->raw[1]));
        }
        if (offsets.size() >= 8) {
            capture.baselineEv = std::clamp(median(offsets), -2.0, 4.0);
            capture.baselineFromJpeg = true;
            break;
        }
    }
}

QImage readScaledJpeg(const QByteArray &jpeg, int targetWidth, int *fullWidth = nullptr, int *fullHeight = nullptr)
{
    QByteArray copy = jpeg;
    QBuffer buffer(&copy);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer, "jpeg");
    reader.setAutoTransform(false);
    const QSize size = reader.size();
    if (fullWidth) {
        *fullWidth = size.width();
    }
    if (fullHeight) {
        *fullHeight = size.height();
    }
    if (size.isValid() && targetWidth > 0 && size.width() > targetWidth) {
        const int longSide = std::max(size.width(), size.height());
        const double scale = static_cast<double>(targetWidth) / longSide;
        reader.setScaledSize(QSize(std::max(1, static_cast<int>(std::lround(size.width() * scale))),
                                   std::max(1, static_cast<int>(std::lround(size.height() * scale)))));
    }
    return reader.read();
}

void appendBe16(QByteArray &out, uint16_t value)
{
    out.append(static_cast<char>(value >> 8));
    out.append(static_cast<char>(value & 0xFF));
}


void putBe32(QByteArray &out, int offset, uint32_t value)
{
    qToBigEndian<quint32>(value, reinterpret_cast<uchar *>(out.data()) + offset);
}

uint32_t alignUp(qsizetype value, uint32_t alignment)
{
    return static_cast<uint32_t>((value + alignment - 1) / alignment * alignment);
}

bool readDump(const QString &path, std::vector<uint16_t> &samples, QString &error)
{
    QFile file(path);
    // EXR SN files are longer; their image lies in the same first 2172 rows.
    if ((file.size() != kDumpBytes && file.size() != kSnDumpBytes) || !file.open(QIODevice::ReadOnly)) {
        error = QStringLiteral("Unable to read %1 as an F200EXR dump.").arg(path);
        return false;
    }
    const size_t sampleCount = static_cast<size_t>(kDumpWidth) * kDumpHeight;
    samples.resize(sampleCount);
    const qint64 bytes = static_cast<qint64>(sampleCount * 2);
    if (file.read(reinterpret_cast<char *>(samples.data()), bytes) != bytes) {
        error = QStringLiteral("Unable to read the samples of %1.").arg(path);
        return false;
    }
    if constexpr (Q_BYTE_ORDER == Q_BIG_ENDIAN) {
        for (uint16_t &sample : samples) {
            sample = qFromLittleEndian(sample);
        }
    }
    return true;
}

// Black per CFA position of the dump from the masked columns, and the read
// noise. 0xFFFF marks padding. The two sets have opposite column phases of the
// ~6 ADU readout-channel offset, so each file is measured on its own.
void measureBlack(const std::vector<uint16_t> &samples, std::array<double, 4> &black, double &noise)
{
    double variance = 0.0;
    for (int parity = 0; parity < 4; ++parity) {
        const int rowParity = parity >> 1;
        const int colParity = parity & 1;
        double sum = 0.0;
        double squares = 0.0;
        size_t count = 0;
        for (int y = 30 + rowParity; y < 2140; y += 2) {
            for (int x = 4 + colParity; x < 28; x += 2) {
                const uint16_t value = samples[static_cast<size_t>(y) * kDumpWidth + x];
                if (value >= kWhiteLevel) {
                    continue;
                }
                sum += value;
                squares += static_cast<double>(value) * value;
                ++count;
            }
        }
        if (count > 1000) {
            const double mean = sum / count;
            black[static_cast<size_t>(parity)] = mean;
            variance += std::max(0.0, squares / count - mean * mean);
        } else {
            variance += 80.0 * 80.0;
        }
    }
    noise = std::sqrt(variance / 4.0);
}

// Level of one CFA position against another, as a gain and an offset, from the
// image itself.
//
// The masked columns do not give the black of the image area exactly, and the
// positions do not read alike: the .AM image area sits 6-9 ADU below the .RAW
// one on even columns and 3-5 ADU above on odd ones, and within each set the
// second green reads a few ADU (and up to ~1% in gain) off the first. The merge
// uses every photosite's value directly, so in pushed shadows those differences
// show as a checkerboard and a 2-pixel grid.
//
// Each photosite y is compared with the reference position interpolated at the
// same physical point (exact for linear gradients, so brightness gradients in
// the scene do not pass for an offset), summed over 16 x 16 pixel blocks, and a
// line y = gain * x + offset is fitted to the block sums. Blocks with a sample
// near clipping are left out. With too little range of levels gain and offset
// cannot be told apart, and the gain is taken as 1.
template <typename Reference>
bool fitAgainst(const std::vector<uint16_t> &ys, int yParity, double yBlack, double xBlack,
                Reference reference, double &gain, double &offset)
{
    constexpr int kBlock = 16;
    const int rowPhase = yParity >> 1;
    const int colPhase = yParity & 1;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    size_t n = 0;
    // Stay 3 pixels inside the image area so every reference sample exists.
    for (int by = kCfaTop + 4; by + kBlock <= kCfaTop + kCfaHeight - 4; by += kBlock) {
        for (int bx = kCfaLeft + 4; bx + kBlock <= kCfaLeft + kCfaWidth - 4; bx += kBlock) {
            double a = 0.0;
            double b = 0.0;
            int count = 0;
            bool clipped = false;
            for (int y = by + ((rowPhase - by) & 1); y < by + kBlock && !clipped; y += 2) {
                for (int x = bx + ((colPhase - bx) & 1); x < bx + kBlock; x += 2) {
                    const uint16_t v = ys[static_cast<size_t>(y) * kDumpWidth + x];
                    double r = 0.0;
                    if (v > 14000 || !reference(y, x, r)) {
                        clipped = true;
                        break;
                    }
                    a += r;
                    b += v;
                    ++count;
                }
            }
            if (clipped || count == 0) {
                continue;
            }
            const double x = a / count - xBlack;
            const double y = b / count - yBlack;
            if (x < 5.0) {
                continue;
            }
            sx += x; sy += y; sxx += x * x; sxy += x * y;
            ++n;
        }
    }
    if (n < 100) {
        return false;
    }
    const double spread = sxx / n - (sx / n) * (sx / n);
    gain = spread > 400.0 ? (n * sxy - sx * sy) / (n * sxx - sx * sx) : 1.0;
    offset = (sy - gain * sx) / n;
    return gain > 0.05 && gain < 20.0 && std::fabs(offset) < 200.0;
}

// Brings the second green of a set (dump parity 2) to its first (parity 1),
// against the average of its four diagonal first-green neighbours: the offset
// goes into black[2], the gain is returned.
double balanceGreens(const std::vector<uint16_t> &samples, std::array<double, 4> &black)
{
    const auto diagonalGreens = [&](int y, int x, double &value) {
        const auto at = [&](int yy, int xx) { return samples[static_cast<size_t>(yy) * kDumpWidth + xx]; };
        const uint16_t a = at(y - 1, x - 1);
        const uint16_t b = at(y - 1, x + 1);
        const uint16_t c = at(y + 1, x - 1);
        const uint16_t d = at(y + 1, x + 1);
        if (std::max({a, b, c, d}) > 14000) {
            return false;
        }
        value = 0.25 * (a + b + c + d);
        return true;
    };
    double gain = 1.0;
    double offset = 0.0;
    if (!fitAgainst(samples, 2, black[2], black[1], diagonalGreens, gain, offset)) {
        return 1.0;
    }
    black[2] += offset;
    return gain;
}

// Level of the .AM set against the .RAW set, per CFA position. An .AM
// photosite (y, x) lies at (y + 1/2, x + 1/2) of the .RAW grid, so it is
// compared with the bilinear value of the .RAW photosites of the same colour
// around that point: (y, x), (y, x + 2), (y + 2, x), (y + 2, x + 2) with weights
// 9, 3, 3, 1 (/16). The offset is folded into mainBlack, so the .RAW set stays
// the reference.
std::array<double, 3> fitMainToSub(const std::vector<uint16_t> &sub,
                                   const std::array<double, 4> &subBlack,
                                   const std::vector<uint16_t> &main,
                                   std::array<double, 4> &mainBlack,
                                   std::array<double, 4> *parityGains = nullptr)
{
    const auto subAt = [&](int y, int x, double &value) {
        const auto at = [&](int yy, int xx) { return sub[static_cast<size_t>(yy) * kDumpWidth + xx]; };
        const uint16_t a = at(y, x);
        const uint16_t b = at(y, x + 2);
        const uint16_t c = at(y + 2, x);
        const uint16_t d = at(y + 2, x + 2);
        if (std::max({a, b, c, d}) > 14000) {
            return false;
        }
        value = (9.0 * a + 3.0 * b + 3.0 * c + d) / 16.0;
        return true;
    };
    std::array<double, 4> fitted = {1.0, 1.0, 1.0, 1.0};
    for (int parity = 0; parity < 4; ++parity) {
        double gain = 1.0;
        double offset = 0.0;
        if (fitAgainst(main, parity, mainBlack[static_cast<size_t>(parity)],
                       subBlack[static_cast<size_t>(parity)], subAt, gain, offset)) {
            fitted[static_cast<size_t>(parity)] = gain;
            mainBlack[static_cast<size_t>(parity)] += offset;
        }
    }
    if (parityGains) {
        *parityGains = fitted;
    }
    // Dump RGGB: parity 0 = R, 1 and 2 = G, 3 = B.
    return {fitted[0], 0.5 * (fitted[1] + fitted[2]), fitted[3]};
}

} // namespace

// ---------------------------------------------------------------------------

bool isRawDump(const QString &path)
{
    const QFileInfo info(path);
    return (info.suffix().compare(QLatin1String("raw"), Qt::CaseInsensitive) == 0 &&
            info.isFile() && info.size() == kDumpBytes) ||
        isSnDump(path);
}

bool isSnDump(const QString &path)
{
    // A normal-sized .AM is the second set of a .RAW shot and opens with it.
    const QFileInfo info(path);
    return info.suffix().compare(QLatin1String("am"), Qt::CaseInsensitive) == 0 &&
        info.isFile() && info.size() == kSnDumpBytes;
}

QString findCompanionJpeg(const QString &rawPath)
{
    const QFileInfo rawInfo(rawPath);
    static const QRegularExpression namePattern(QStringLiteral("^(.*?)(\\d{4})$"));
    const QRegularExpressionMatch match = namePattern.match(rawInfo.completeBaseName());
    if (!match.hasMatch()) {
        return QString();
    }
    const QString prefix = match.captured(1);
    const int number = match.captured(2).toInt();

    QList<QDir> folders;
    folders.append(rawInfo.dir());
    // The camera starts a new DCIM folder (104_FUJI after 103_FUJI) when it rolls
    // over, and the JPEG can land in it.
    QDir parent = rawInfo.dir();
    if (parent.cdUp()) {
        static const QRegularExpression folderPattern(QStringLiteral("^(\\d{3})"));
        const QRegularExpressionMatch folderMatch = folderPattern.match(rawInfo.dir().dirName());
        if (folderMatch.hasMatch()) {
            const int folderNumber = folderMatch.captured(1).toInt();
            const QStringList siblings = parent.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QString &sibling : siblings) {
                const QRegularExpressionMatch siblingMatch = folderPattern.match(sibling);
                if (siblingMatch.hasMatch() && siblingMatch.captured(1).toInt() == folderNumber + 1) {
                    folders.append(QDir(parent.filePath(sibling)));
                }
            }
        }
    }

    const QDateTime rawTime = rawInfo.lastModified();
    QString fallback;
    for (int step = 1; step <= 2; ++step) {
        const int candidateNumber = number + step > 9999 ? number + step - 9999 : number + step;
        const QString base = prefix + QStringLiteral("%1").arg(candidateNumber, 4, 10, QLatin1Char('0'));
        for (int f = 0; f < folders.size(); ++f) {
            for (const QString &extension : {QStringLiteral(".JPG"), QStringLiteral(".jpg"), QStringLiteral(".jpeg")}) {
                const QFileInfo candidate(folders[f].filePath(base + extension));
                if (!candidate.isFile()) {
                    continue;
                }
                // The JPEG is saved a second or two after the dump.
                const qint64 seconds = std::llabs(rawTime.secsTo(candidate.lastModified()));
                if (seconds <= 120) {
                    return candidate.absoluteFilePath();
                }
                if (fallback.isEmpty() && f == 0 && step == 1) {
                    fallback = candidate.absoluteFilePath();
                }
            }
        }
    }
    return fallback;
}

QString findCompanionMain(const QString &rawPath)
{
    const QFileInfo rawInfo(rawPath);
    static const QRegularExpression namePattern(QStringLiteral("^(.*?)(\\d{4})$"));
    const QRegularExpressionMatch match = namePattern.match(rawInfo.completeBaseName());
    if (!match.hasMatch()) {
        return QString();
    }
    const int number = match.captured(2).toInt();
    const int previous = number > 1 ? number - 1 : 9999;
    const QString base = match.captured(1) + QStringLiteral("%1").arg(previous, 4, 10, QLatin1Char('0'));

    QList<QDir> folders;
    folders.append(rawInfo.dir());
    // After a folder roll-over the .AM can be the last file of the previous folder.
    QDir parent = rawInfo.dir();
    static const QRegularExpression folderPattern(QStringLiteral("^(\\d{3})"));
    const QRegularExpressionMatch folderMatch = folderPattern.match(rawInfo.dir().dirName());
    if (folderMatch.hasMatch() && parent.cdUp()) {
        const int folderNumber = folderMatch.captured(1).toInt();
        for (const QString &sibling : parent.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
            const QRegularExpressionMatch siblingMatch = folderPattern.match(sibling);
            if (siblingMatch.hasMatch() && siblingMatch.captured(1).toInt() == folderNumber - 1) {
                folders.append(QDir(parent.filePath(sibling)));
            }
        }
    }
    for (const QDir &folder : folders) {
        for (const QString &extension : {QStringLiteral(".AM"), QStringLiteral(".am")}) {
            const QFileInfo candidate(folder.filePath(base + extension));
            if (candidate.isFile() && candidate.size() == kDumpBytes &&
                std::llabs(candidate.lastModified().secsTo(rawInfo.lastModified())) <= 120) {
                return candidate.absoluteFilePath();
            }
        }
    }
    return QString();
}

void mergeSets(const std::vector<float> &subRgb,
               const std::vector<float> &mainRgb,
               std::vector<float> &merged,
               int &width,
               int &height)
{
    // Lattice coordinates: a site at (y, x) in sub-set pixels maps to
    // p = x + y, q = x - y. Sub sites (i, j) land on p + q even, main sites
    // (i + 1/2, j + 1/2) on p + q odd, so the union is a square lattice in (p, q).
    constexpr double kScale = 1.41421356237309515; // Output pixels per set pixel
    const int w = kCfaWidth;
    const int h = kCfaHeight;
    width = static_cast<int>((w - 1) * kScale);
    height = static_cast<int>((h - 1) * kScale);
    merged.assign(static_cast<size_t>(width) * height * 3, 0.0f);

    const auto site = [&](int p, int q) -> const float * {
        if (((p + q) & 1) == 0) {
            const int i = std::clamp((p - q) / 2, 0, h - 1);
            const int j = std::clamp((p + q) / 2, 0, w - 1);
            return subRgb.data() + (static_cast<size_t>(i) * w + j) * 3;
        }
        const int i = std::clamp((p - q - 1) / 2, 0, h - 1);
        const int j = std::clamp((p + q - 1) / 2, 0, w - 1);
        return mainRgb.data() + (static_cast<size_t>(i) * w + j) * 3;
    };
    const auto catmullRom = [](double t, double *weights) {
        const double t2 = t * t;
        const double t3 = t2 * t;
        weights[0] = -0.5 * t3 + t2 - 0.5 * t;
        weights[1] = 1.5 * t3 - 2.5 * t2 + 1.0;
        weights[2] = -1.5 * t3 + 2.0 * t2 + 0.5 * t;
        weights[3] = 0.5 * t3 - 0.5 * t2;
    };

    superccd::parallel::forRows(height, 16, [&](int row, unsigned) {
        float *out = merged.data() + static_cast<size_t>(row) * width * 3;
        const double y = row / kScale;
        for (int col = 0; col < width; ++col) {
            const double x = col / kScale;
            const double p = x + y;
            const double q = x - y;
            const int p0 = static_cast<int>(std::floor(p));
            const int q0 = static_cast<int>(std::floor(q));
            double wp[4];
            double wq[4];
            catmullRom(p - p0, wp);
            catmullRom(q - q0, wq);
            double sum[3] = {0.0, 0.0, 0.0};
            for (int a = 0; a < 4; ++a) {
                for (int b = 0; b < 4; ++b) {
                    const float *value = site(p0 - 1 + a, q0 - 1 + b);
                    const double weight = wp[a] * wq[b];
                    sum[0] += weight * value[0];
                    sum[1] += weight * value[1];
                    sum[2] += weight * value[2];
                }
            }
            out[col * 3 + 0] = static_cast<float>(std::max(0.0, sum[0]));
            out[col * 3 + 1] = static_cast<float>(std::max(0.0, sum[1]));
            out[col * 3 + 2] = static_cast<float>(std::max(0.0, sum[2]));
        }
    });
}

MergeMode chooseMergeMode(const Capture &capture, bool useBothSets)
{
    if (!capture.hasMain || !useBothSets) {
        return MergeMode::SingleSet;
    }
    // EXR DR exposes the .AM set about 1.9 EV shorter (ratio 0.26); every other
    // mode exposes both alike (ratio 1.00 +- 1%).
    return capture.mainGain[1] < 0.8 ? MergeMode::DynamicRange : MergeMode::Resolution;
}

const char *mergeModeName(MergeMode mode)
{
    switch (mode) {
    case MergeMode::Resolution: return "resolution (both sets, joint demosaic)";
    case MergeMode::DynamicRange: return "dynamic range (EXR DR highlight merge)";
    default: return "single set";
    }
}

namespace {

// GBRG crop coordinates: G where row + column is even, R on odd rows, B on even rows.
inline int cfaColor(int i, int j)
{
    if (((i + j) & 1) == 0) {
        return 1;
    }
    return (i & 1) ? 0 : 2;
}

// Normalized CFA of one set: 0 = black, 1.0 = .RAW white. gain holds, per
// dump CFA position, the set's response relative to the .RAW set's first green
// and is divided out.
// All positions of both sets share one scale, range (white minus the .RAW
// set's mean black): only the black offset differs between positions. A scale
// per position would differ by a few parts in 10,000 once the blacks are
// fitted, which is half an ADU at mid levels and enough to leave a faint
// 2-pixel grid in pushed shadows.
double referenceRange(const Capture &capture)
{
    return kWhiteLevel - 0.25 * (capture.black[0] + capture.black[1] + capture.black[2] + capture.black[3]);
}

// rawClipped, when given, flags the photosites at the raw white level. That is
// the one place clipping is exact: the parity gains here and the green
// equilibration after spread a clipped green over 0.994 to 1.007.
std::vector<float> normalizedCfa(const std::vector<uint16_t> &samples,
                                 const std::array<double, 4> &dumpBlack,
                                 const std::array<double, 4> &gain,
                                 double range,
                                 std::vector<uint8_t> *rawClipped = nullptr)
{
    std::vector<uint16_t> raw;
    extractCfa(samples, raw);
    if (rawClipped) {
        rawClipped->assign(raw.size(), 0);
        for (size_t index = 0; index < raw.size(); ++index) {
            (*rawClipped)[index] = raw[index] >= kWhiteLevel ? 1 : 0;
        }
    }
    const std::array<double, 4> blacks = cfaBlackLevels(dumpBlack);
    std::vector<float> cfa(raw.size());
    superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
        for (int j = 0; j < kCfaWidth; ++j) {
            const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
            const double black = blacks[static_cast<size_t>((i & 1) * 2 + (j & 1))];
            const double value = (raw[index] - black) / range;
            const int parity = ((i + kCfaTop) & 1) * 2 + ((j + kCfaLeft) & 1);
            cfa[index] = static_cast<float>(std::max(0.0, value) / gain[static_cast<size_t>(parity)]);
        }
    });
    return cfa;
}

// Per CFA position, the .AM set's response relative to the .RAW set's first
// green: its own fit to the .RAW set times the .RAW set's green balance.
std::array<double, 4> mainResponse(const Capture &capture)
{
    std::array<double, 4> response {};
    for (size_t p = 0; p < 4; ++p) {
        response[p] = capture.mainParityGain[p] * capture.parityGain[p];
    }
    return response;
}

// AMaZE on a normalized CFA. range is the level mapped to code 65535.
bool demosaicNormalized(const std::vector<float> &cfa,
                        double range,
                        std::vector<float> &rgb,
                        QString &error)
{
    std::vector<uint16_t> codes(cfa.size());
    const float scale = static_cast<float>(65535.0 / range);
    for (size_t i = 0; i < cfa.size(); ++i) {
        codes[i] = static_cast<uint16_t>(std::clamp(cfa[i] * scale + 0.5f, 0.0f, 65535.0f));
    }
    SuperCCDMetadata metadata;
    metadata.whiteLevel = 65535;
    std::vector<uint16_t> demosaiced;
    int width = 0;
    int height = 0;
    if (!demosaicSparseBayerAmaze(codes, kCfaWidth, kCfaHeight, metadata, demosaiced, width, height, error)) {
        return false;
    }
    if (width != kCfaWidth || height != kCfaHeight) {
        error = QStringLiteral("Unexpected demosaic size %1x%2.").arg(width).arg(height);
        return false;
    }
    rgb.resize(demosaiced.size());
    const float back = static_cast<float>(range / 65535.0);
    for (size_t i = 0; i < demosaiced.size(); ++i) {
        rgb[i] = demosaiced[i] * back;
    }
    return true;
}

// Lattice addressing. A .RAW site (i, j) sits at p = i + j, q = j - i; the .AM
// site (i, j) is half a pixel down and right, at p = i + j + 1, q = j - i.
struct LatticeSite {
    bool sub;
    size_t index;
};

inline LatticeSite latticeSite(int p, int q)
{
    const bool sub = ((p + q) & 1) == 0;
    const int i = std::clamp(sub ? (p - q) / 2 : (p - q - 1) / 2, 0, kCfaHeight - 1);
    const int j = std::clamp(sub ? (p + q) / 2 : (p + q - 1) / 2, 0, kCfaWidth - 1);
    return {sub, static_cast<size_t>(i) * kCfaWidth + j};
}

// Joint reconstruction on the two-set lattice.
//
// Together the two sets sample a 45-degree lattice with one photosite every
// 0.71 px, which can hold detail up to twice the frequency of one set along
// the rows and columns. Demosaicing each set alone cannot use that: its own
// photosites are 1 px apart, so finer detail is already aliased in its result.
//
// Instead every photosite becomes a luminance sample: its measured value plus
// the colour difference (green minus its colour) at that point. Colour
// differences change slowly in real scenes, so they are taken from the
// demosaic of each set and smoothed, which also removes its colour moire.
// Luminance is then interpolated from all photosites of both sets, and colour
// is added back from the smoothed differences.
// Box mean of a plane over (2r + 1) x (2r + 1), edges normalized by the number
// of samples inside.
void boxMean(std::vector<float> &plane, int width, int height, int radius)
{
    std::vector<float> temp(plane.size());
    superccd::parallel::forRows(height, 32, [&](int y, unsigned) {
        const float *row = plane.data() + static_cast<size_t>(y) * width;
        float *out = temp.data() + static_cast<size_t>(y) * width;
        double sum = 0.0;
        int count = 0;
        for (int x = 0; x <= std::min(radius, width - 1); ++x) {
            sum += row[x];
            ++count;
        }
        for (int x = 0; x < width; ++x) {
            out[x] = static_cast<float>(sum / count);
            const int add = x + radius + 1;
            const int remove = x - radius;
            if (add < width) {
                sum += row[add];
                ++count;
            }
            if (remove >= 0) {
                sum -= row[remove];
                --count;
            }
        }
    });
    superccd::parallel::forRanges(0, static_cast<size_t>(width), 64, [&](size_t begin, size_t end, unsigned) {
        for (size_t x = begin; x < end; ++x) {
            double sum = 0.0;
            int count = 0;
            for (int y = 0; y <= std::min(radius, height - 1); ++y) {
                sum += temp[static_cast<size_t>(y) * width + x];
                ++count;
            }
            for (int y = 0; y < height; ++y) {
                plane[static_cast<size_t>(y) * width + x] = static_cast<float>(sum / count);
                const int add = y + radius + 1;
                const int remove = y - radius;
                if (add < height) {
                    sum += temp[static_cast<size_t>(add) * width + x];
                    ++count;
                }
                if (remove >= 0) {
                    sum -= temp[static_cast<size_t>(remove) * width + x];
                    --count;
                }
            }
        }
    });
}

// Lattice equilibration of the luminance samples.
//
// Every photosite of both sets becomes a luminance sample, and there are eight
// kinds of photosite: two sets times four CFA positions. A small error that
// belongs to one kind (a black level a few ADU off, the green imbalance,
// crosstalk, a fit that is slightly out) repeats with the kind, so it shows as
// a regular pattern in pushed shadows: a checkerboard between the sets, a
// 2-pixel grid within one. For smooth content all eight kinds sample the same
// luminance, so their local averages must agree. Each kind's average over a
// 9 x 9 neighbourhood is compared with the average of all photosites there; a
// small difference (an error) is removed, a large one (detail that falls
// unevenly on the kinds) is left alone. Only that low-frequency difference is
// touched.
void equilibrateLattice(std::vector<float> &subLuminance, std::vector<float> &mainLuminance)
{
    const int w = kCfaWidth;
    const int h = kCfaHeight;
    // Local mean of all photosites of both sets.
    std::vector<float> all(subLuminance.size());
    for (size_t i = 0; i < all.size(); ++i) {
        all[i] = 0.5f * (subLuminance[i] + mainLuminance[i]);
    }
    boxMean(all, w, h, 4);

    const int hw = w / 2;
    const int hh = h / 2;
    for (std::vector<float> *plane : {&subLuminance, &mainLuminance}) {
        for (int pi = 0; pi < 2; ++pi) {
            for (int pj = 0; pj < 2; ++pj) {
                // This kind's samples on their own quarter-size grid; a radius
                // of 2 there spans the same 9 x 9 neighbourhood.
                std::vector<float> kind(static_cast<size_t>(hw) * hh);
                for (int y = 0; y < hh; ++y) {
                    for (int x = 0; x < hw; ++x) {
                        kind[static_cast<size_t>(y) * hw + x] =
                            (*plane)[static_cast<size_t>(2 * y + pi) * w + 2 * x + pj];
                    }
                }
                boxMean(kind, hw, hh, 2);
                superccd::parallel::forRows(hh, 32, [&](int y, unsigned) {
                    for (int x = 0; x < hw; ++x) {
                        const size_t index = static_cast<size_t>(2 * y + pi) * w + 2 * x + pj;
                        const double own = kind[static_cast<size_t>(y) * hw + x];
                        const double local = all[index];
                        const double difference = local - own;
                        const double limit = 0.0006 + 0.015 * std::max(0.0, local);
                        const double t = std::fabs(difference) / limit;
                        if (t >= 2.0) {
                            continue;
                        }
                        const double weight = t <= 1.0 ? 1.0 : 2.0 - t;
                        (*plane)[index] = static_cast<float>((*plane)[index] + difference * weight);
                    }
                });
            }
        }
    }
}

void mergeSetsJoint(const std::vector<float> &subCfa,
                    const std::vector<float> &mainCfa,
                    const std::vector<float> &subRgb,
                    const std::vector<float> &mainRgb,
                    std::vector<float> &merged,
                    int &width,
                    int &height,
                    float greenClip,
                    double readNoise,
                    double shotNoise)
{
    const size_t count = static_cast<size_t>(kCfaWidth) * kCfaHeight;
    // Per set: smoothed colour differences G - R and G - B, and the lattice
    // luminance of each photosite.
    struct SetPlanes {
        std::vector<float> greenMinusRed;
        std::vector<float> greenMinusBlue;
        std::vector<float> luminance;
    };
    const auto planesFor = [&](const std::vector<float> &rgb) {
        SetPlanes planes;
        planes.greenMinusRed.resize(count);
        planes.greenMinusBlue.resize(count);
        // Where green is clipped the colour difference is wrong: red and blue
        // still read their true, higher value, so the difference says purple.
        // The smoothing averages only reliable photosites (normalized
        // convolution), so that colour does not spread onto unclipped
        // neighbours; where everything around is clipped the site keeps its own
        // value and the renderer's highlight repair takes over.
        //
        // The smoothing also stops at colour edges. Brightness at a red or blue
        // photosite is its measured value plus this difference, so a difference
        // averaged across a red roof and blue sky makes those photosites wrong
        // while the green ones are exact: the error alternates across the
        // lattice along the edge and shows as a row of squares. Neighbours whose
        // colour difference is far from the centre's (another colour) are
        // therefore left out (a bilateral filter); in flat areas the full
        // smoothing still removes colour noise and moire.
        constexpr int kRadius = 2;
        constexpr double kSpatialSigma = 1.2;
        double spatial[2 * kRadius + 1][2 * kRadius + 1];
        for (int dy = -kRadius; dy <= kRadius; ++dy) {
            for (int dx = -kRadius; dx <= kRadius; ++dx) {
                spatial[dy + kRadius][dx + kRadius] =
                    std::exp(-0.5 * (dx * dx + dy * dy) / (kSpatialSigma * kSpatialSigma));
            }
        }
        // The noise model is that of one photosite, but the demosaic has
        // already smoothed the colour differences: on DSCF4283 (ISO 400) they
        // vary 4 to 5 times less than the model says. Judged by the model, an
        // orange crane against foliage passed for the same colour, its
        // difference was averaged with the foliage's, and every red photosite on
        // it came out 7% too bright, a dot grid along the beams. The noise the
        // differences really have is measured here (median deviation from their
        // 3 x 3 mean, against the model's) and the model scaled to it.
        // The measure reads about half the deviation found directly on flat
        // areas (it sees the demosaic's correlated noise only in part), so it
        // is not followed below this.
        constexpr double kMinColourNoiseScale = 0.15;
        double noiseScale = 1.0;
        {
            constexpr int kSampleStep = 3;
            std::vector<float> ratios;
            ratios.reserve(static_cast<size_t>(kCfaHeight / kSampleStep) * (kCfaWidth / kSampleStep) * 2);
            for (int i = 1; i + 1 < kCfaHeight; i += kSampleStep) {
                for (int j = 1; j + 1 < kCfaWidth; j += kSampleStep) {
                    const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
                    const double green = rgb[index * 3 + 1];
                    double meanRed = 0.0;
                    double meanBlue = 0.0;
                    bool clipped = false;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const size_t n = static_cast<size_t>(i + dy) * kCfaWidth + (j + dx);
                            clipped = clipped || rgb[n * 3 + 1] >= 0.99 * greenClip;
                            meanRed += rgb[n * 3 + 1] - rgb[n * 3 + 0];
                            meanBlue += rgb[n * 3 + 1] - rgb[n * 3 + 2];
                        }
                    }
                    if (clipped) {
                        continue;
                    }
                    const double model = 1.41421356237309515 *
                        std::sqrt(readNoise * readNoise + shotNoise * std::max(0.0, green));
                    ratios.push_back(static_cast<float>(
                        std::fabs(green - rgb[index * 3 + 0] - meanRed / 9.0) / model));
                    ratios.push_back(static_cast<float>(
                        std::fabs(green - rgb[index * 3 + 2] - meanBlue / 9.0) / model));
                }
            }
            if (ratios.size() > 1000) {
                const auto middle = ratios.begin() + static_cast<std::ptrdiff_t>(ratios.size() / 2);
                std::nth_element(ratios.begin(), middle, ratios.end());
                // Median absolute value to deviation, and the 3 x 3 mean
                // subtracted (its own share of the noise, 1/9 of the variance).
                const double measured = *middle * 1.4826 * std::sqrt(9.0 / 8.0);
                noiseScale = std::clamp(measured, kMinColourNoiseScale, 1.0);
            }
        }
        superccd::parallel::forRows(kCfaHeight, 16, [&](int i, unsigned) {
            for (int j = 0; j < kCfaWidth; ++j) {
                const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
                const double greenHere = rgb[index * 3 + 1];
                const double redHere = greenHere - rgb[index * 3 + 0];
                const double blueHere = greenHere - rgb[index * 3 + 2];
                // Range: three times the noise of a colour difference at this
                // level (two noisy values, so sqrt(2) of one), plus a little
                // demosaic error. A real colour edge is far larger. Below the
                // noise the filter must never stop: brightness at red and blue
                // photosites would then be cleaner than at green ones, and the
                // grain would alternate across the lattice.
                const double level = std::max(0.0, greenHere);
                const double noise =
                    noiseScale * 1.41421356237309515 * std::sqrt(readNoise * readNoise + shotNoise * level);
                const double range = 3.0 * noise + 0.03 * level;
                const double inverseRange = 1.0 / (2.0 * range * range);
                double red = 0.0;
                double blue = 0.0;
                double weights = 0.0;
                for (int dy = -kRadius; dy <= kRadius; ++dy) {
                    const int y = std::clamp(i + dy, 0, kCfaHeight - 1);
                    for (int dx = -kRadius; dx <= kRadius; ++dx) {
                        const int x = std::clamp(j + dx, 0, kCfaWidth - 1);
                        const size_t n = static_cast<size_t>(y) * kCfaWidth + x;
                        const double green = rgb[n * 3 + 1];
                        if (green >= 0.99 * greenClip) {
                            continue; // Clipped green: no reliable colour difference
                        }
                        const double r = green - rgb[n * 3 + 0];
                        const double bl = green - rgb[n * 3 + 2];
                        const double distance = (r - redHere) * (r - redHere) + (bl - blueHere) * (bl - blueHere);
                        const double w = spatial[dy + kRadius][dx + kRadius] * std::exp(-distance * inverseRange);
                        red += w * r;
                        blue += w * bl;
                        weights += w;
                    }
                }
                if (weights > 1e-6) {
                    planes.greenMinusRed[index] = static_cast<float>(red / weights);
                    planes.greenMinusBlue[index] = static_cast<float>(blue / weights);
                } else {
                    planes.greenMinusRed[index] = static_cast<float>(redHere);
                    planes.greenMinusBlue[index] = static_cast<float>(blueHere);
                }
            }
        });
        return planes;
    };
    StageTimer timer;
    SetPlanes sub = planesFor(subRgb);
    SetPlanes main = planesFor(mainRgb);

    // Each set keeps its own colour differences. They then match its own
    // measured values exactly, so a black error on red or blue (which differs
    // a little between the sets even after the .AM fit) cancels out instead of
    // turning into a grid. Mixing the two sets' differences was tried and left
    // a column pattern in pushed shadows; it bought nothing measurable.

    const auto luminanceFor = [&](const std::vector<float> &cfa, SetPlanes &planes) {
        planes.luminance.resize(count);
        for (int i = 0; i < kCfaHeight; ++i) {
            for (int j = 0; j < kCfaWidth; ++j) {
                const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
                const int color = cfaColor(i, j);
                const float difference = color == 0 ? planes.greenMinusRed[index]
                    : (color == 2 ? planes.greenMinusBlue[index] : 0.0f);
                planes.luminance[index] = cfa[index] + difference;
            }
        }
    };
    timer.mark("joint: colour differences");
    luminanceFor(subCfa, sub);
    luminanceFor(mainCfa, main);
    timer.mark("joint: luminance samples");
    // Even out the grain between green and red/blue photosites. After white
    // balance a red or blue sample carries about twice the noise of a green one
    // (less signal, multiplied up), and the two alternate across the lattice:
    // the grain's strength then alternates too, a fine pattern the renderer's
    // per-channel tone curve turns into colour in the shadows. Where a red or
    // blue sample differs from the average of its green neighbours by no more
    // than its noise, it is moved halfway there, which brings its noise down to
    // that of a green sample. Larger differences are detail and stay as they
    // are. Green samples are never changed, so neighbours are read unaltered.
    for (const bool isSub : {true, false}) {
        SetPlanes &planes = isSub ? sub : main;
        superccd::parallel::forRows(kCfaHeight, 16, [&](int i, unsigned) {
            for (int j = 0; j < kCfaWidth; ++j) {
                if (cfaColor(i, j) == 1) {
                    continue;
                }
                const int p = i + j + (isSub ? 0 : 1);
                const int q = j - i;
                const auto green = [&](int pp, int qq) {
                    const LatticeSite site = latticeSite(pp, qq);
                    return static_cast<double>((site.sub ? sub : main).luminance[site.index]);
                };
                // Nearest greens: the two of the other set along the lattice
                // (0.71 px) and the four diagonal ones of the same set (1 px).
                const double neighbours = (2.0 * (green(p, q - 1) + green(p, q + 1)) +
                                           green(p - 1, q - 1) + green(p + 1, q + 1) +
                                           green(p - 1, q + 1) + green(p + 1, q - 1)) / 8.0;
                const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
                const double value = planes.luminance[index];
                const double level = std::max(0.0, neighbours);
                const double noise = std::sqrt(readNoise * readNoise + shotNoise * level);
                const double difference = value - neighbours;
                const double t = std::fabs(difference) / (3.0 * noise);
                if (t >= 1.0) {
                    continue;
                }
                const double fade = (1.0 - t * t);
                planes.luminance[index] = static_cast<float>(value - 0.5 * difference * fade);
            }
        });
    }
    timer.mark("joint: grain evening");
    equilibrateLattice(sub.luminance, main.luminance);
    timer.mark("joint: lattice equilibration");

    constexpr double kScale = 1.41421356237309515;
    width = static_cast<int>((kCfaWidth - 1) * kScale);
    height = static_cast<int>((kCfaHeight - 1) * kScale);
    merged.assign(static_cast<size_t>(width) * height * 3, 0.0f);

    // Luminance: a band-limited reconstruction on the OUTPUT grid's own axes.
    // The lattice of both sets has one photosite per output pixel of area and
    // can hold row and column detail up to 0.71 cycles per output pixel, more
    // than the 0.5 the output grid can carry. Interpolating along the
    // lattice's diagonal axes passed that excess through, and it folded back as
    // stair-stepped edges and blocky, square-textured noise; a filter in output
    // x and y over the photosites around each pixel keeps only what the grid
    // can hold.
    //
    // Lanczos-6, cut off at 0.85 of the output Nyquist. A wide kernel keeps
    // aliasing down (stripes beyond the grid: Lanczos-3 let 17.8% fold back,
    // Lanczos-6 1.2%). Cutting at the Nyquist itself left noise and edges at
    // full strength right up to the pixel limit, which reads as a fine square
    // grid (21% of the energy at the lamp and roof of DSCF4169 in the top band,
    // against 6% for one set). At 0.85 that matches one set (6%), aliasing is
    // 0.4%, and detail one set cannot record at all stays 4x more accurate.
    //
    // Computed separably. In output pixels each set is a regular rectangular
    // grid with pitch sqrt(2): .RAW photosite (i, j) at (sqrt(2) i, sqrt(2) j),
    // .AM photosite (i, j) half a step further down and right. The filter is
    // separable in output x and y, so per set it is a pass along j for every
    // output column, then a pass along i for every output row, with the
    // weights computed once per column and per row. This is the same sum over
    // the same photosites (|dx| and |dy| below the reach, indices clamped at
    // the borders) as evaluating every photosite for every pixel, which took
    // about 15 s for 12 MP; this takes a fraction of a second.
    constexpr double kTaps = 6.0;
    constexpr double kCut = 0.85;
    constexpr double kReach = kTaps / kCut;
    const auto kernel = [](double t) {
        t = std::fabs(t * kCut);
        if (t < 1e-8) return 1.0;
        if (t >= kTaps) return 0.0;
        const double a = 3.14159265358979323846 * t;
        return kTaps * std::sin(a) * std::sin(a / kTaps) / (a * a);
    };
    // Taps of one axis: for each output coordinate, the first set index and
    // the weights of all set indices within the reach (indices may run past
    // the edge; they are clamped when read). Also the nearest indices (within
    // 1.5 output pixels) for the ringing limit.
    const int maxTaps = static_cast<int>(std::ceil(2.0 * kReach / kScale)) + 2;
    struct AxisTaps {
        std::vector<int> first;
        std::vector<int> count;
        std::vector<float> weight; // maxTaps per output coordinate
        std::vector<double> sum;
        std::vector<int> nearFirst;
        std::vector<int> nearCount;
    };
    const auto axisTaps = [&](int outputSize, double offset) {
        AxisTaps taps;
        taps.first.resize(static_cast<size_t>(outputSize));
        taps.count.resize(static_cast<size_t>(outputSize));
        taps.weight.assign(static_cast<size_t>(outputSize) * maxTaps, 0.0f);
        taps.sum.resize(static_cast<size_t>(outputSize));
        taps.nearFirst.resize(static_cast<size_t>(outputSize));
        taps.nearCount.resize(static_cast<size_t>(outputSize));
        for (int o = 0; o < outputSize; ++o) {
            // Set index k sits at kScale * (k + offset) output pixels.
            const double centre = o / kScale - offset;
            const int lo = static_cast<int>(std::floor(centre - kReach / kScale));
            const int hi = static_cast<int>(std::ceil(centre + kReach / kScale));
            int first = 0;
            int n = 0;
            double sum = 0.0;
            for (int k = lo; k <= hi; ++k) {
                const double d = o - kScale * (k + offset);
                if (std::fabs(d) >= kReach) {
                    continue;
                }
                if (n == 0) {
                    first = k;
                }
                const double w = kernel(d);
                taps.weight[static_cast<size_t>(o) * maxTaps + (k - first)] = static_cast<float>(w);
                sum += w;
                n = k - first + 1;
            }
            taps.first[static_cast<size_t>(o)] = first;
            taps.count[static_cast<size_t>(o)] = n;
            taps.sum[static_cast<size_t>(o)] = sum;
            const int nearLo = static_cast<int>(std::ceil(centre - 1.5 / kScale));
            const int nearHi = static_cast<int>(std::floor(centre + 1.5 / kScale));
            taps.nearFirst[static_cast<size_t>(o)] = nearLo;
            taps.nearCount[static_cast<size_t>(o)] = std::max(0, nearHi - nearLo + 1);
        }
        return taps;
    };
    const AxisTaps subCols = axisTaps(width, 0.0);
    const AxisTaps subRows = axisTaps(height, 0.0);
    const AxisTaps mainCols = axisTaps(width, 0.5);
    const AxisTaps mainRows = axisTaps(height, 0.5);

    // Pass along j: for every set row i and output column, the weighted sum.
    const auto horizontalPass = [&](const std::vector<float> &plane, const AxisTaps &cols) {
        std::vector<float> pass(static_cast<size_t>(kCfaHeight) * width);
        superccd::parallel::forRows(kCfaHeight, 8, [&](int i, unsigned) {
            const float *line = plane.data() + static_cast<size_t>(i) * kCfaWidth;
            float *target = pass.data() + static_cast<size_t>(i) * width;
            for (int col = 0; col < width; ++col) {
                const int first = cols.first[static_cast<size_t>(col)];
                const int n = cols.count[static_cast<size_t>(col)];
                const float *w = cols.weight.data() + static_cast<size_t>(col) * maxTaps;
                double sum = 0.0;
                for (int k = 0; k < n; ++k) {
                    sum += w[k] * line[std::clamp(first + k, 0, kCfaWidth - 1)];
                }
                target[col] = static_cast<float>(sum);
            }
        });
        return pass;
    };
    const std::vector<float> subPass = horizontalPass(sub.luminance, subCols);
    const std::vector<float> mainPass = horizontalPass(main.luminance, mainCols);

    superccd::parallel::forRows(height, 16, [&](int row, unsigned) {
        float *out = merged.data() + static_cast<size_t>(row) * width * 3;
        const double y = row / kScale;
        for (int col = 0; col < width; ++col) {
            const double x = col / kScale;
            // Pass along i for both sets, then normalize by the total weight.
            double total = 0.0;
            const auto verticalPass = [&](const std::vector<float> &pass, const AxisTaps &rows) {
                const int first = rows.first[static_cast<size_t>(row)];
                const int n = rows.count[static_cast<size_t>(row)];
                const float *w = rows.weight.data() + static_cast<size_t>(row) * maxTaps;
                for (int k = 0; k < n; ++k) {
                    total += w[k] * pass[static_cast<size_t>(std::clamp(first + k, 0, kCfaHeight - 1)) * width + col];
                }
            };
            verticalPass(subPass, subRows);
            verticalPass(mainPass, mainRows);
            const double weights = subCols.sum[static_cast<size_t>(col)] * subRows.sum[static_cast<size_t>(row)] +
                mainCols.sum[static_cast<size_t>(col)] * mainRows.sum[static_cast<size_t>(row)];
            // Range of the nearest photosites of both sets limits ringing.
            double low = 1.0e30;
            double high = -1.0e30;
            const auto nearRange = [&](const std::vector<float> &plane, const AxisTaps &rows, const AxisTaps &cols) {
                const int i0 = rows.nearFirst[static_cast<size_t>(row)];
                const int ni = rows.nearCount[static_cast<size_t>(row)];
                const int j0 = cols.nearFirst[static_cast<size_t>(col)];
                const int nj = cols.nearCount[static_cast<size_t>(col)];
                for (int a = 0; a < ni; ++a) {
                    const int i = std::clamp(i0 + a, 0, kCfaHeight - 1);
                    for (int b = 0; b < nj; ++b) {
                        const double v = plane[static_cast<size_t>(i) * kCfaWidth + std::clamp(j0 + b, 0, kCfaWidth - 1)];
                        low = std::min(low, v);
                        high = std::max(high, v);
                    }
                }
            };
            nearRange(sub.luminance, subRows, subCols);
            nearRange(main.luminance, mainRows, mainCols);
            double luminance = total / weights;
            if (low <= high) {
                luminance = std::clamp(luminance, low, high);
            }
            double greenMinusRed = 0.0;
            double greenMinusBlue = 0.0;
            // Colour: each set's colour difference interpolated on its own grid,
            // then the two averaged. Taking them from the nearest photosites,
            // which alternate between the sets, turned the small difference
            // between the sets' colour into a pattern (at 0.293 cycles/px).
            const auto bilinearAt = [&](const SetPlanes &planes, double yy, double xx, double &red, double &blue) {
                yy = std::clamp(yy, 0.0, static_cast<double>(kCfaHeight - 1));
                xx = std::clamp(xx, 0.0, static_cast<double>(kCfaWidth - 1));
                const int y0 = std::min(static_cast<int>(yy), kCfaHeight - 2);
                const int x0 = std::min(static_cast<int>(xx), kCfaWidth - 2);
                const double fy = yy - y0;
                const double fx = xx - x0;
                const size_t i00 = static_cast<size_t>(y0) * kCfaWidth + x0;
                const size_t i01 = i00 + 1;
                const size_t i10 = i00 + kCfaWidth;
                const size_t i11 = i10 + 1;
                const double w00 = (1 - fy) * (1 - fx), w01 = (1 - fy) * fx, w10 = fy * (1 - fx), w11 = fy * fx;
                red = w00 * planes.greenMinusRed[i00] + w01 * planes.greenMinusRed[i01] +
                    w10 * planes.greenMinusRed[i10] + w11 * planes.greenMinusRed[i11];
                blue = w00 * planes.greenMinusBlue[i00] + w01 * planes.greenMinusBlue[i01] +
                    w10 * planes.greenMinusBlue[i10] + w11 * planes.greenMinusBlue[i11];
            };
            double subRed = 0.0, subBlue = 0.0, mainRed = 0.0, mainBlue = 0.0;
            bilinearAt(sub, y, x, subRed, subBlue);
            bilinearAt(main, y - 0.5, x - 0.5, mainRed, mainBlue); // .AM site (i, j) is at (i + 1/2, j + 1/2)
            greenMinusRed = 0.5 * (subRed + mainRed);
            greenMinusBlue = 0.5 * (subBlue + mainBlue);
            // No clipping at zero: in dark, noisy areas values just below zero
            // are normal, and clipping some channels and not others turned the
            // grain's fine structure into a colour pattern. The renderer copes
            // with values at or below zero.
            out[col * 3 + 0] = static_cast<float>(luminance - greenMinusRed);
            out[col * 3 + 1] = static_cast<float>(luminance);
            out[col * 3 + 2] = static_cast<float>(luminance - greenMinusBlue);
        }
    });
}

// --- Sensor defects ------------------------------------------------------------

// Photosites of the same colour around (i, j): for green the four diagonal
// neighbours and the four two photosites away along the axes, for red and blue
// the eight two photosites away.
constexpr int kGreenNeighbours[8][2] = {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-2, 0}, {2, 0}, {0, -2}, {0, 2}};
constexpr int kColourNeighbours[8][2] = {{-2, -2}, {-2, 0}, {-2, 2}, {0, -2}, {0, 2}, {2, -2}, {2, 0}, {2, 2}};
constexpr int kDefectMargin = 3;
// How far a photosite must stand out from all its same-colour neighbours, in
// noise deviations, to count as a defect without a saved map.
constexpr float kDefectThreshold = 8.0f;
// Largest bump the surrounding photosites of other colours may show, in noise
// deviations: real detail spread by the lens shows there, a defect does not.
constexpr float kNeighbourBump = 3.0f;
// Bright detail can light one photosite more than its neighbours too (glints on
// sunlit leaves at ISO 100). Defects stand much further out: measured on 250
// shots, the photosites that read high in most of them exceed the median of
// their neighbours by at least 5.7 times the neighbours' own spread (half of
// them by 17x), the one-off finds by 4.2x at the median. Without a saved map a
// photosite therefore has to clear 5x.
constexpr float kSpreadRatio = 5.0f;
// With both pixel sets, where the spread test cannot tell: the most the other
// set may rise at the same place, as a share of the photosite's own rise, for it
// to count as a defect. A point of light raises the nearest photosites of the
// other set by about half of its peak.
constexpr float kCrossSetRise = 0.2f;
// Normalized level from which a photosite may be clipped (white is about 1.0
// before the green balance, which moves it by up to a few percent).
constexpr float kNearClip = 0.9f;

const int (*sameColourNeighbours(int i, int j))[2]
{
    return ((i + j) & 1) == 0 ? kGreenNeighbours : kColourNeighbours;
}

struct DefectScore {
    float excess = 0.0f; // Beyond the nearest same-colour neighbour, in deviations (+ bright, - dark)
    float bump = 0.0f;   // Largest bump of the other-colour neighbours, in deviations
    float median = 0.0f; // Median of the same-colour neighbours
};

DefectScore scorePhotosite(const std::vector<float> &cfa, int i, int j, float readNoise, float shotNoise)
{
    const auto at = [&](int y, int x) { return cfa[static_cast<size_t>(y) * kCfaWidth + x]; };
    const auto deviation = [&](float level) {
        return std::sqrt(readNoise * readNoise + shotNoise * std::max(level, 0.0f));
    };
    float values[8];
    const int (*offsets)[2] = sameColourNeighbours(i, j);
    for (int k = 0; k < 8; ++k) {
        values[k] = at(i + offsets[k][0], j + offsets[k][1]);
    }
    const float highest = *std::max_element(values, values + 8);
    const float lowest = *std::min_element(values, values + 8);
    std::sort(values, values + 8);
    DefectScore score;
    score.median = 0.5f * (values[3] + values[4]);
    const float v = at(i, j);
    const float sd = deviation(score.median);
    score.excess = v > highest ? (v - highest) / sd : (v < lowest ? (v - lowest) / sd : 0.0f);
    // The four photosites next to it (the other colours), each against its own
    // same-colour neighbours two photosites away along the axes.
    constexpr int kNext[4][2] = {{0, 1}, {0, -1}, {1, 0}, {-1, 0}};
    for (const auto &d : kNext) {
        const int y = i + d[0];
        const int x = j + d[1];
        float around[4] = {at(y - 2, x), at(y + 2, x), at(y, x - 2), at(y, x + 2)};
        std::sort(around, around + 4);
        const float reference = 0.5f * (around[1] + around[2]);
        const float bump = (at(y, x) - reference) / deviation(reference);
        if (std::fabs(bump) > std::fabs(score.bump)) {
            score.bump = bump;
        }
    }
    return score;
}

// Replaces each listed photosite of the given set by the median of its
// same-colour neighbours that are not defects themselves.
size_t repairPhotosites(std::vector<float> &cfa, int set, const std::vector<Photosite> &defects)
{
    std::vector<size_t> indices;
    for (const Photosite &p : defects) {
        if (p.set == set && p.row >= kDefectMargin && p.row < kCfaHeight - kDefectMargin &&
            p.col >= kDefectMargin && p.col < kCfaWidth - kDefectMargin) {
            indices.push_back(static_cast<size_t>(p.row) * kCfaWidth + static_cast<size_t>(p.col));
        }
    }
    std::sort(indices.begin(), indices.end());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    const auto isDefect = [&](size_t index) { return std::binary_search(indices.begin(), indices.end(), index); };
    std::vector<float> replacement(indices.size());
    for (size_t n = 0; n < indices.size(); ++n) {
        const int i = static_cast<int>(indices[n] / kCfaWidth);
        const int j = static_cast<int>(indices[n] % kCfaWidth);
        float values[8];
        int count = 0;
        const int (*offsets)[2] = sameColourNeighbours(i, j);
        for (int k = 0; k < 8; ++k) {
            const size_t neighbour =
                static_cast<size_t>(i + offsets[k][0]) * kCfaWidth + static_cast<size_t>(j + offsets[k][1]);
            if (!isDefect(neighbour)) {
                values[count++] = cfa[neighbour];
            }
        }
        if (count == 0) {
            replacement[n] = cfa[indices[n]];
            continue;
        }
        std::sort(values, values + count);
        replacement[n] = (count & 1) ? values[count / 2] : 0.5f * (values[count / 2 - 1] + values[count / 2]);
    }
    for (size_t n = 0; n < indices.size(); ++n) {
        cfa[indices[n]] = replacement[n];
    }
    return indices.size();
}

// Noise of a normalized CFA (1.0 = white): read noise from the masked columns,
// shot noise for ~0.5 e-/ADU at ISO 100. The .AM set is normalized to the .RAW
// set's exposure (by mainResponse), which in EXR DR scales it up by 1 / gain,
// about 4x at DR800: its noise grows by the same factor (read noise) and its
// square root (shot noise, per normalized level).
void cfaNoise(const Capture &capture, bool main, float &readNoise, float &shotNoise)
{
    const double range = referenceRange(capture);
    const double iso = capture.metadata.iso > 0 ? capture.metadata.iso : 100.0;
    double scale = 1.0;
    if (main) {
        const std::array<double, 4> response = mainResponse(capture);
        scale = 4.0 / (response[0] + response[1] + response[2] + response[3]);
    }
    readNoise = static_cast<float>((main ? capture.mainBlackNoise : capture.blackNoise) / range * scale);
    shotNoise = static_cast<float>(2.0 * (iso / 100.0) / range * scale);
}

struct OtherSet;
std::vector<Photosite> findDefectsAgainst(const std::vector<float> &cfa, int set, float read, float shot,
                                          const OtherSet *other);

// The other pixel set of a capture, normalized like the one being checked.
struct OtherSet {
    const std::vector<float> *cfa = nullptr;
    float readNoise = 0.0f;
    float shotNoise = 0.0f;
};

OtherSet otherSet(const Capture &capture, int set, const std::vector<float> *cfa)
{
    OtherSet other;
    if (cfa != nullptr && !cfa->empty()) {
        other.cfa = cfa;
        cfaNoise(capture, set == 0, other.readNoise, other.shotNoise);
    }
    return other;
}

// Finds and repairs the defects of one set (0 .RAW, 1 .AM) of a normalized CFA.
// other, when given, is the other set's normalized CFA before any repair.
size_t removeDefects(const Capture &capture, const DevelopOptions &options, int set, std::vector<float> &cfa,
                     const std::vector<float> *other)
{
    std::vector<Photosite> defects;
    for (const Photosite &p : options.knownDefects) {
        if (p.set == set) {
            defects.push_back(p);
        }
    }
    if (options.removeDefects) {
        float readNoise = 0.0f;
        float shotNoise = 0.0f;
        cfaNoise(capture, set == 1, readNoise, shotNoise);
        const OtherSet reference = otherSet(capture, set, other);
        const std::vector<Photosite> found =
            findDefectsAgainst(cfa, set, readNoise, shotNoise, reference.cfa ? &reference : nullptr);
        defects.insert(defects.end(), found.begin(), found.end());
    }
    return defects.empty() ? 0 : repairPhotosites(cfa, set, defects);
}

// How much the other set lights up at a photosite's place: the largest rise of
// its four nearest photosites (half a photosite away diagonally, any colour)
// over their own same-colour surroundings, in this set's units. A real point of
// light reaches them through the lens (it spreads over about 4 photosites at
// f/4.6), a defect of one photosite does not. clipped is set when one of them is
// near white, where nothing can be told.
float otherSetRise(const OtherSet &other, int set, int i, int j, bool &clipped)
{
    const auto at = [&](int y, int x) { return (*other.cfa)[static_cast<size_t>(y) * kCfaWidth + x]; };
    // The .AM photosite (i, j) sits at (i + 1/2, j + 1/2) in .RAW coordinates.
    const int d = set == 0 ? -1 : 1;
    static constexpr int kNearest[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    float rise = 0.0f;
    clipped = false;
    for (const auto &offset : kNearest) {
        const int y = i + d * offset[0];
        const int x = j + d * offset[1];
        const float value = at(y, x);
        clipped = clipped || value >= kNearClip;
        float around[4] = {at(y - 2, x), at(y + 2, x), at(y, x - 2), at(y, x + 2)};
        std::sort(around, around + 4);
        rise = std::max(rise, value - 0.5f * (around[1] + around[2]));
    }
    return rise;
}

std::vector<Photosite> findDefectsAgainst(const std::vector<float> &cfa, int set, float read, float shot,
                                          const OtherSet *other)
{
    std::vector<std::vector<Photosite>> rows(kCfaHeight);
    superccd::parallel::forRows(kCfaHeight - 2 * kDefectMargin, 32, [&](int r, unsigned) {
        const int i = r + kDefectMargin;
        const auto at = [&](int y, int x) { return cfa[static_cast<size_t>(y) * kCfaWidth + x]; };
        for (int j = kDefectMargin; j < kCfaWidth - kDefectMargin; ++j) {
            // Quick test first: beyond every same-colour neighbour by the threshold.
            const float v = at(i, j);
            const int (*offsets)[2] = sameColourNeighbours(i, j);
            float highest = -1e30f;
            float lowest = 1e30f;
            for (int k = 0; k < 8; ++k) {
                const float n = at(i + offsets[k][0], j + offsets[k][1]);
                highest = std::max(highest, n);
                lowest = std::min(lowest, n);
            }
            const float sdHigh = std::sqrt(read * read + shot * std::max(highest, 0.0f));
            const float sdLow = std::sqrt(read * read + shot * std::max(lowest, 0.0f));
            if (v - highest <= kDefectThreshold * sdHigh && lowest - v <= kDefectThreshold * sdLow) {
                continue;
            }
            // Nothing is judged next to clipping: a photosite just below white
            // among clipped ones is normal there.
            if (highest >= kNearClip || v >= kNearClip) {
                continue;
            }
            // Only bright ones: none of the photosites that misread in many shots
            // reads dark, while dark one-offs were all real detail. Dead or stuck
            // photosites are left to the saved map (marked by hand).
            if (v - highest <= kDefectThreshold * sdHigh) {
                continue;
            }
            const DefectScore score = scorePhotosite(cfa, i, j, read, shot);
            if (score.excess <= kDefectThreshold) {
                continue;
            }
            const float spread = highest - score.median;
            bool defect = score.bump < kNeighbourBump && v - score.median > kSpreadRatio * std::max(spread, read);
            if (!defect && other != nullptr) {
                // In busy bright texture a defect may fail those tests: the
                // texture moves its neighbours, and a strong one leaks a little
                // into them. The other pixel set then decides. It looks at the same
                // place half a photosite away, and the lens spreads any real point
                // of light over several photosites (about 4 across at f/4.6), so
                // real detail shows in it too, while a defect is in one set only.
                bool clipped = false;
                const float rise = otherSetRise(*other, set, i, j, clipped);
                defect = !clipped && rise < kCrossSetRise * (v - score.median);
            }
            if (defect) {
                rows[static_cast<size_t>(i)].push_back({set, i, j});
            }
        }
    });
    std::vector<Photosite> defects;
    for (const auto &row : rows) {
        defects.insert(defects.end(), row.begin(), row.end());
    }
    return defects;
}

} // namespace

std::vector<Photosite> findDefects(const std::vector<float> &cfa, int set, double readNoise, double shotNoise)
{
    return findDefectsAgainst(cfa, set, static_cast<float>(readNoise), static_cast<float>(shotNoise), nullptr);
}

std::vector<Photosite> detectCaptureDefects(const Capture &capture)
{
    std::vector<std::vector<float>> cfas;
    cfas.push_back(normalizedCfa(capture.samples, capture.black, capture.parityGain, referenceRange(capture)));
    if (capture.hasMain) {
        cfas.push_back(
            normalizedCfa(capture.mainSamples, capture.mainBlack, mainResponse(capture), referenceRange(capture)));
    }
    std::vector<Photosite> all;
    for (int set = 0; set < static_cast<int>(cfas.size()); ++set) {
        float readNoise = 0.0f;
        float shotNoise = 0.0f;
        cfaNoise(capture, set == 1, readNoise, shotNoise);
        const OtherSet other = otherSet(capture, set, cfas.size() == 2 ? &cfas[static_cast<size_t>(1 - set)] : nullptr);
        const std::vector<Photosite> found =
            findDefectsAgainst(cfas[static_cast<size_t>(set)], set, readNoise, shotNoise, other.cfa ? &other : nullptr);
        all.insert(all.end(), found.begin(), found.end());
    }
    return all;
}

QString defectMapKey(const Capture &capture)
{
    QString key = capture.metadata.model.isEmpty() ? QStringLiteral("F200EXR") : capture.metadata.model;
    if (!capture.jpeg.cameraSerial.isEmpty()) {
        key += QLatin1Char(' ') + capture.jpeg.cameraSerial;
    }
    return key;
}

namespace {
QString defectMapPath(const QString &key)
{
    QString folder = qEnvironmentVariable("SUPERCCD_DEFECT_MAP_DIR");
    if (folder.isEmpty()) {
        folder = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) +
                 QStringLiteral("/sensor-defects");
    }
    QString name = key;
    name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]+")), QStringLiteral("_"));
    return QDir(folder).filePath(name + QStringLiteral(".json"));
}
} // namespace

std::vector<Photosite> loadDefectMap(const QString &key)
{
    std::vector<Photosite> defects;
    QFile file(defectMapPath(key));
    if (!file.open(QIODevice::ReadOnly)) {
        return defects;
    }
    const QJsonArray list = QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("photosites")).toArray();
    for (const QJsonValue &value : list) {
        const QJsonArray entry = value.toArray();
        if (entry.size() == 3) {
            const Photosite p{entry[0].toInt(), entry[1].toInt(), entry[2].toInt()};
            if ((p.set == 0 || p.set == 1) && p.row >= 0 && p.row < kCfaHeight && p.col >= 0 && p.col < kCfaWidth) {
                defects.push_back(p);
            }
        }
    }
    return defects;
}

bool saveDefectMap(const QString &key, const std::vector<Photosite> &defects)
{
    const QString path = defectMapPath(key);
    QDir().mkpath(QFileInfo(path).absolutePath());
    if (defects.empty()) {
        return !QFileInfo::exists(path) || QFile::remove(path);
    }
    QJsonArray list;
    for (const Photosite &p : defects) {
        list.append(QJsonArray{p.set, p.row, p.col});
    }
    QJsonObject root;
    root.insert(QStringLiteral("camera"), key);
    root.insert(QStringLiteral("comment"),
                QStringLiteral("Sensor defects of this camera body: [set (0 .RAW, 1 .AM), row, column] "
                               "in the decoded CFA area. Replaced from their neighbours on every develop."));
    root.insert(QStringLiteral("photosites"), list);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.write(QJsonDocument(root).toJson());
    return file.commit();
}

std::vector<Photosite> recurringDefects(const std::vector<std::vector<Photosite>> &perShot, int minimumShots)
{
    std::vector<std::pair<Photosite, int>> counts;
    std::vector<Photosite> all;
    for (const auto &shot : perShot) {
        all.insert(all.end(), shot.begin(), shot.end());
    }
    const auto less = [](const Photosite &a, const Photosite &b) {
        return std::tie(a.set, a.row, a.col) < std::tie(b.set, b.row, b.col);
    };
    std::sort(all.begin(), all.end(), less);
    std::vector<Photosite> recurring;
    for (size_t i = 0; i < all.size();) {
        size_t j = i;
        while (j < all.size() && all[j] == all[i]) {
            ++j;
        }
        if (static_cast<int>(j - i) >= minimumShots) {
            recurring.push_back(all[i]);
        }
        i = j;
    }
    return recurring;
}

bool findDefectNear(const Capture &capture, double row, double col, Photosite &found)
{
    constexpr int kRadius = 3;
    constexpr float kMinimumExcess = 4.0f; // A defect marked by hand still has to stand out
    float best = 0.0f;
    for (int set = 0; set < (capture.hasMain ? 2 : 1); ++set) {
        const std::vector<float> cfa = set == 0
            ? normalizedCfa(capture.samples, capture.black, capture.parityGain, referenceRange(capture))
            : normalizedCfa(capture.mainSamples, capture.mainBlack, mainResponse(capture), referenceRange(capture));
        float readNoise = 0.0f;
        float shotNoise = 0.0f;
        cfaNoise(capture, set == 1, readNoise, shotNoise);
        // The .AM photosite (i, j) sits at (i + 1/2, j + 1/2) in .RAW coordinates.
        const double r = set == 0 ? row : row - 0.5;
        const double c = set == 0 ? col : col - 0.5;
        const int i0 = static_cast<int>(std::lround(r));
        const int j0 = static_cast<int>(std::lround(c));
        for (int i = std::max(i0 - kRadius, kDefectMargin);
             i <= std::min(i0 + kRadius, kCfaHeight - 1 - kDefectMargin); ++i) {
            for (int j = std::max(j0 - kRadius, kDefectMargin);
                 j <= std::min(j0 + kRadius, kCfaWidth - 1 - kDefectMargin); ++j) {
                const DefectScore score = scorePhotosite(cfa, i, j, readNoise, shotNoise);
                // Weighed down by how much the surroundings move with it.
                const float strength = std::fabs(score.excess) - std::max(0.0f, std::fabs(score.bump) - 1.0f);
                if (strength > best) {
                    best = strength;
                    found = {set, i, j};
                }
            }
        }
    }
    return best >= kMinimumExcess;
}

namespace {

} // namespace

void mergeDynamicRangeCfa(const Capture &capture,
                          const DevelopOptions &options,
                          std::vector<float> &cfa,
                          DevelopResult &stats,
                          std::vector<uint8_t> *clipped)
{
    cfa = normalizedCfa(capture.samples, capture.black, capture.parityGain, referenceRange(capture));
    std::vector<uint8_t> mainClipped;
    std::vector<float> main = normalizedCfa(capture.mainSamples, capture.mainBlack, mainResponse(capture),
                                            referenceRange(capture), clipped ? &mainClipped : nullptr);
    {
        const std::vector<float> rawReference = cfa;
        stats.repairedPhotosites = removeDefects(capture, options, 0, cfa, &main);
        stats.repairedPhotosites += removeDefects(capture, options, 1, main, &rawReference);
    }
    superccd::SrMergeParams params;
    params.start = options.transitionStart;
    params.width = options.transitionWidth;
    params.smoothness = options.transitionSmoothness;

    const auto at = [&](int i, int j) {
        i = std::clamp(i, 0, kCfaHeight - 1);
        j = std::clamp(j, 0, kCfaWidth - 1);
        return static_cast<double>(main[static_cast<size_t>(i) * kCfaWidth + j]);
    };
    std::vector<uint8_t> state(cfa.size(), 0); // 1 blended, 2 replaced
    superccd::parallel::forRows(kCfaHeight, 16, [&](int i, unsigned) {
        for (int j = 0; j < kCfaWidth; ++j) {
            const size_t index = static_cast<size_t>(i) * kCfaWidth + j;
            const double s = cfa[index];
            double weight = superccd::srBlendWeight(s, params);
            if (s >= 0.999) {
                weight = 1.0; // Clipped: the .RAW value carries no information
            }
            if (weight <= 0.0) {
                continue;
            }
            // .AM value at this .RAW site. .AM site (i', j') lies at
            // (i' + 1/2, j' + 1/2) and has the colour of .RAW site (i', j').
            double projected;
            if (cfaColor(i, j) == 1) {
                // Greens of the other set at (+1/2, +1/2) and (-1/2, -1/2).
                projected = 0.5 * (at(i, j) + at(i - 1, j - 1));
            } else {
                // Same colour at (+1/2, +1/2), (-3/2, +1/2), (+1/2, -3/2), (-3/2, -3/2).
                projected = (9.0 * at(i, j) + 3.0 * at(i - 2, j) + 3.0 * at(i, j - 2) +
                             at(i - 2, j - 2)) / 16.0;
            }
            if (s >= 0.999) {
                projected = std::max(projected, s); // Never darker than the clip
            }
            cfa[index] = static_cast<float>(s + weight * (projected - s));
            state[index] = weight >= 1.0 ? 2 : 1;
        }
    });
    if (clipped) {
        // A site is clipped where any .AM photosite projected onto it clipped
        // (the same taps as above).
        const auto clippedAt = [&](int i, int j) {
            i = std::clamp(i, 0, kCfaHeight - 1);
            j = std::clamp(j, 0, kCfaWidth - 1);
            return mainClipped[static_cast<size_t>(i) * kCfaWidth + j] != 0;
        };
        clipped->assign(cfa.size(), 0);
        superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
            for (int j = 0; j < kCfaWidth; ++j) {
                const bool any = cfaColor(i, j) == 1
                    ? clippedAt(i, j) || clippedAt(i - 1, j - 1)
                    : clippedAt(i, j) || clippedAt(i - 2, j) || clippedAt(i, j - 2) || clippedAt(i - 2, j - 2);
                (*clipped)[static_cast<size_t>(i) * kCfaWidth + j] = any ? 1 : 0;
            }
        });
    }
    stats.peak = 1.0;
    stats.blendedSites = 0;
    stats.replacedSites = 0;
    for (size_t i = 0; i < cfa.size(); ++i) {
        stats.peak = std::max(stats.peak, static_cast<double>(cfa[i]));
        stats.blendedSites += state[i] == 1;
        stats.replacedSites += state[i] == 2;
    }
}

namespace {

// Local green equilibration.
//
// The two greens of the CFA (on red rows and on blue rows) do not read alike,
// and the difference is not a constant: it moves with brightness and with the
// colour around each photosite (light leaking in from the red or blue
// neighbours). The global fits remove most of it; what remains is a few ADU
// that changes across the frame, and in pushed shadows it still shows as a
// 2-pixel grid.
//
// Here the average of each green over a 9 x 9 window is compared. Where they
// differ by little (an imbalance, not detail: real detail makes the two
// averages differ by much more) both are moved to their mean. Only that
// low-frequency difference is touched; the photosite-to-photosite detail and
// the colour stay as measured.
void equilibrateGreens(std::vector<float> &cfa)
{
    constexpr int kRadius = 4;
    const int w = kCfaWidth;
    const int h = kCfaHeight;
    // Summed-area tables of the greens on even rows (a) and on odd rows (b).
    std::vector<double> sumA(static_cast<size_t>(w + 1) * (h + 1), 0.0);
    std::vector<double> sumB(sumA.size(), 0.0);
    std::vector<double> countA(sumA.size(), 0.0);
    std::vector<double> countB(sumA.size(), 0.0);
    for (int i = 0; i < h; ++i) {
        double rowA = 0.0, rowB = 0.0, rowCountA = 0.0, rowCountB = 0.0;
        for (int j = 0; j < w; ++j) {
            if (cfaColor(i, j) == 1) {
                const double v = cfa[static_cast<size_t>(i) * w + j];
                if ((i & 1) == 0) {
                    rowA += v;
                    rowCountA += 1.0;
                } else {
                    rowB += v;
                    rowCountB += 1.0;
                }
            }
            const size_t at = static_cast<size_t>(i + 1) * (w + 1) + (j + 1);
            const size_t above = static_cast<size_t>(i) * (w + 1) + (j + 1);
            sumA[at] = sumA[above] + rowA;
            sumB[at] = sumB[above] + rowB;
            countA[at] = countA[above] + rowCountA;
            countB[at] = countB[above] + rowCountB;
        }
    }
    const auto box = [&](const std::vector<double> &table, int i0, int j0, int i1, int j1) {
        return table[static_cast<size_t>(i1) * (w + 1) + j1] - table[static_cast<size_t>(i0) * (w + 1) + j1] -
            table[static_cast<size_t>(i1) * (w + 1) + j0] + table[static_cast<size_t>(i0) * (w + 1) + j0];
    };
    std::vector<float> corrected = cfa;
    superccd::parallel::forRows(h, 32, [&](int i, unsigned) {
        for (int j = 0; j < w; ++j) {
            if (cfaColor(i, j) != 1) {
                continue;
            }
            const int i0 = std::max(0, i - kRadius);
            const int j0 = std::max(0, j - kRadius);
            const int i1 = std::min(h, i + kRadius + 1);
            const int j1 = std::min(w, j + kRadius + 1);
            const double na = box(countA, i0, j0, i1, j1);
            const double nb = box(countB, i0, j0, i1, j1);
            if (na < 4.0 || nb < 4.0) {
                continue;
            }
            const double meanA = box(sumA, i0, j0, i1, j1) / na;
            const double meanB = box(sumB, i0, j0, i1, j1) / nb;
            const double difference = meanA - meanB;
            // An imbalance is a few ADU and about 1% at most. Beyond that the
            // difference is detail falling unevenly on the two greens: leave it.
            const double level = std::max(0.0, 0.5 * (meanA + meanB));
            const double limit = 0.0006 + 0.015 * level; // ~10 ADU in the shadows
            const double t = std::fabs(difference) / limit;
            if (t >= 2.0) {
                continue;
            }
            const double weight = t <= 1.0 ? 1.0 : 2.0 - t;
            const double shift = 0.5 * difference * weight;
            const size_t index = static_cast<size_t>(i) * w + j;
            corrected[index] = static_cast<float>(cfa[index] + ((i & 1) == 0 ? -shift : shift));
        }
    });
    cfa = std::move(corrected);
}

// White balance around the demosaic. Demosaics assume the difference between
// colours changes slowly, which holds for a white-balanced image. In camera RGB
// a neutral grey has red and blue at about half of green, so every neutral edge
// is a large colour step and comes out with false colour (cyan and yellow on
// lamp posts and antennas). The CFA is therefore scaled by the as-shot white
// balance before demosaicing and merging, and the scale is divided out after,
// so the result is camera RGB as before. Nothing is filtered.
std::array<double, 3> whiteBalance(const Capture &capture)
{
    std::array<double, 3> multipliers = {1.0, 1.0, 1.0};
    for (size_t c = 0; c < 3; ++c) {
        if (capture.neutral[c] > 1e-6) {
            multipliers[c] = capture.neutral[1] / capture.neutral[c];
        }
    }
    return multipliers;
}

std::array<double, 3> balancedClip(const std::array<double, 3> &clip,
                                   const std::array<double, 3> &multipliers)
{
    return {clip[0] * multipliers[0], clip[1] * multipliers[1], clip[2] * multipliers[2]};
}

// Separable Gaussian blur of a small grid, in place, with a normalized kernel.
void blurGrid(std::vector<double> &grid, int width, int height, double sigma)
{
    const int radius = std::max(1, static_cast<int>(std::ceil(3.0 * sigma)));
    std::vector<double> kernel(static_cast<size_t>(2 * radius + 1));
    double total = 0.0;
    for (int k = -radius; k <= radius; ++k) {
        kernel[static_cast<size_t>(k + radius)] = std::exp(-0.5 * k * k / (sigma * sigma));
        total += kernel[static_cast<size_t>(k + radius)];
    }
    for (double &value : kernel) {
        value /= total;
    }
    std::vector<double> temp(grid.size(), 0.0);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            double sum = 0.0;
            for (int k = -radius; k <= radius; ++k) {
                const int xx = std::clamp(x + k, 0, width - 1);
                sum += kernel[static_cast<size_t>(k + radius)] * grid[static_cast<size_t>(y) * width + xx];
            }
            temp[static_cast<size_t>(y) * width + x] = sum;
        }
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            double sum = 0.0;
            for (int k = -radius; k <= radius; ++k) {
                const int yy = std::clamp(y + k, 0, height - 1);
                sum += kernel[static_cast<size_t>(k + radius)] * temp[static_cast<size_t>(yy) * width + x];
            }
            grid[static_cast<size_t>(y) * width + x] = sum;
        }
    }
}

// Highlight reconstruction on a white-balanced CFA, before the demosaic.
//
// Where a channel clipped, the channels that did not still carry the shape of
// the light: a sunset clips red and green long before blue, and the clouds in it
// live on in blue alone. Each clipped photosite is rebuilt as an unclipped
// channel of its 2x2 block times the ratio between the two, measured on the
// photosites just under the clip around it.
//
// This runs on the raw photosites on purpose. After a demosaic the photosites
// next to a clipped area carry the clipped values of their neighbours, which is
// exactly where the colour just under the clip has to be read; measured there,
// a sunset comes out too green and too grey.
//
// clipped flags the clipped sites (one byte per site); the flags of the sites
// rebuilt here are cleared. Sites where all three colours clipped keep theirs.
void rebuildClippedCfa(std::vector<float> &cfa,
                       std::vector<uint8_t> &clipped,
                       const std::array<double, 3> &clipLevel)
{
    // One RGB sample per 2x2 block (one R, two G, one B in GBRG). Bit c of
    // bits: a site of colour c in the block clipped.
    const int bw = kCfaWidth / 2;
    const int bh = kCfaHeight / 2;
    const size_t blocks = static_cast<size_t>(bw) * bh;
    std::vector<float> rgb(blocks * 3, 0.0f);
    std::vector<uint8_t> bits(blocks, 0);
    bool any = false;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            const size_t b = static_cast<size_t>(by) * bw + bx;
            float sum[3] = {0.0f, 0.0f, 0.0f};
            int count[3] = {0, 0, 0};
            for (int dy = 0; dy < 2; ++dy) {
                for (int dx = 0; dx < 2; ++dx) {
                    const int i = 2 * by + dy;
                    const int j = 2 * bx + dx;
                    const size_t site = static_cast<size_t>(i) * kCfaWidth + j;
                    const int c = cfaColor(i, j);
                    sum[c] += cfa[site];
                    ++count[c];
                    if (clipped[site]) {
                        bits[b] |= static_cast<uint8_t>(1u << c);
                        any = true;
                    }
                }
            }
            for (int c = 0; c < 3; ++c) {
                rgb[b * 3 + static_cast<size_t>(c)] = count[c] > 0 ? sum[c] / static_cast<float>(count[c]) : 0.0f;
            }
        }
    }
    if (!any) {
        return;
    }

    // Colour is measured one block away from any clipped photosite of the
    // colours involved, so no sample is itself a clipped one.
    std::vector<uint8_t> near(blocks, 0);
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            uint8_t value = 0;
            for (int y = std::max(0, by - 1); y <= std::min(bh - 1, by + 1); ++y) {
                for (int x = std::max(0, bx - 1); x <= std::min(bw - 1, bx + 1); ++x) {
                    value |= bits[static_cast<size_t>(y) * bw + x];
                }
            }
            near[static_cast<size_t>(by) * bw + bx] = value;
        }
    }

    // Ratio fields channel / reference on a coarse grid of cells, at three
    // scales: the clipped sky continues the colour at its own edge, so the
    // finest scale with enough samples wins; deep inside a large clipped area
    // only the coarser ones reach. The brightest samples count far more: a
    // sunset gets more saturated toward its brightest part, and dimmer,
    // cloudier samples would pull the estimate toward grey.
    constexpr int kCell = 4; // blocks per cell side (8 photosites)
    const int gw = (bw + kCell - 1) / kCell;
    const int gh = (bh + kCell - 1) / kCell;
    const size_t cells = static_cast<size_t>(gw) * gh;
    std::array<std::vector<double>, 9> num;
    std::array<std::vector<double>, 9> den;
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) {
            if (r != c) {
                num[static_cast<size_t>(c * 3 + r)].assign(cells, 0.0);
                den[static_cast<size_t>(c * 3 + r)].assign(cells, 0.0);
            }
        }
    }
    for (int by = 0; by < bh; ++by) {
        const size_t cellRow = static_cast<size_t>(by / kCell) * gw;
        for (int bx = 0; bx < bw; ++bx) {
            const size_t b = static_cast<size_t>(by) * bw + bx;
            const float *v = rgb.data() + b * 3;
            for (int c = 0; c < 3; ++c) {
                if ((near[b] >> c) & 1u || v[c] < 0.5 * clipLevel[static_cast<size_t>(c)]) {
                    continue;
                }
                const double level = v[c] / clipLevel[static_cast<size_t>(c)];
                const double weight = level * level * level * level;
                for (int r = 0; r < 3; ++r) {
                    if (r == c || (near[b] >> r) & 1u ||
                        v[r] < 0.02 * clipLevel[static_cast<size_t>(r)]) {
                        continue;
                    }
                    const size_t k = static_cast<size_t>(c * 3 + r);
                    num[k][cellRow + bx / kCell] += weight * v[c] / v[r];
                    den[k][cellRow + bx / kCell] += weight;
                }
            }
        }
    }
    constexpr int kScales = 3;
    constexpr double kScaleSigma[kScales] = {2.0, 6.0, 18.0}; // in cells
    // Sample weight per cell (of up to 16) below which a scale is too thin.
    constexpr double kMinDensity[kScales] = {0.3, 0.1, 1.0e-5};
    std::array<std::array<std::vector<double>, 9>, kScales> numScale;
    std::array<std::array<std::vector<double>, 9>, kScales> denScale;
    for (int scale = 0; scale < kScales; ++scale) {
        for (size_t k = 0; k < 9; ++k) {
            if (!num[k].empty()) {
                numScale[static_cast<size_t>(scale)][k] = num[k];
                denScale[static_cast<size_t>(scale)][k] = den[k];
                blurGrid(numScale[static_cast<size_t>(scale)][k], gw, gh, kScaleSigma[scale]);
                blurGrid(denScale[static_cast<size_t>(scale)][k], gw, gh, kScaleSigma[scale]);
            }
        }
    }

    // A rebuilt channel goes at most 2 EV over its clip: beyond that a light
    // source is a white blob in any rendering, and ratios measured on its glow
    // (sodium lamps, red/blue near 20) would only make noise.
    constexpr double kMaxOverClip = 4.0;

    // A rebuilt channel is its reference times a ratio of 2 to 4, and so is
    // the reference's noise: a dim blue would rebuild red and green far noisier
    // than anything else at their level, more than the noise reduction, which
    // goes by level, takes out. A photosite ratio times brighter has only
    // sqrt(ratio) times the shot noise, so the detail of the reference (its
    // difference from a local mean) is scaled by 1 / sqrt(ratio). Its own
    // photosites are scaled with it, so all three colours of a block keep the
    // same proportions for the demosaic.
    constexpr double kRefSigma = 1.5; // in blocks
    std::vector<float> smooth(blocks * 3, 0.0f);
    for (int c = 0; c < 3; ++c) {
        std::vector<double> mean(blocks, 0.0);
        std::vector<double> mass(blocks, 0.0);
        for (size_t b = 0; b < blocks; ++b) {
            if (!((bits[b] >> c) & 1u)) {
                mean[b] = rgb[b * 3 + static_cast<size_t>(c)];
                mass[b] = 1.0;
            }
        }
        blurGrid(mean, bw, bh, kRefSigma);
        blurGrid(mass, bw, bh, kRefSigma);
        for (size_t b = 0; b < blocks; ++b) {
            smooth[b * 3 + static_cast<size_t>(c)] =
                mass[b] > 1.0e-6 ? static_cast<float>(mean[b] / mass[b]) : rgb[b * 3 + static_cast<size_t>(c)];
        }
    }
    // The reference values the rebuild used, per block: negative where none.
    std::vector<float> reference(blocks * 3, -1.0f);
    std::vector<float> estimate(blocks * 3, 0.0f);
    superccd::parallel::forRows(bh, 16, [&](int by, unsigned) {
        const double gy = std::clamp((by + 0.5) / kCell - 0.5, 0.0, gh - 1.0);
        const int y0 = std::min(static_cast<int>(gy), gh - 1);
        const int y1 = std::min(y0 + 1, gh - 1);
        const double fy = gy - y0;
        for (int bx = 0; bx < bw; ++bx) {
            const size_t b = static_cast<size_t>(by) * bw + bx;
            const uint8_t m = bits[b];
            if (m == 0 || m == 7) {
                continue;
            }
            const double gx = std::clamp((bx + 0.5) / kCell - 0.5, 0.0, gw - 1.0);
            const int x0 = std::min(static_cast<int>(gx), gw - 1);
            const int x1 = std::min(x0 + 1, gw - 1);
            const double fx = gx - x0;
            auto sample = [&](const std::vector<double> &g) {
                const double top = g[static_cast<size_t>(y0) * gw + x0] * (1.0 - fx) +
                                   g[static_cast<size_t>(y0) * gw + x1] * fx;
                const double bottom = g[static_cast<size_t>(y1) * gw + x0] * (1.0 - fx) +
                                      g[static_cast<size_t>(y1) * gw + x1] * fx;
                return top * (1.0 - fy) + bottom * fy;
            };
            double ratios[9] = {};
            double keep[3] = {1.0, 1.0, 1.0};
            for (int c = 0; c < 3; ++c) {
                if (!((m >> c) & 1u)) {
                    continue;
                }
                for (int r = 0; r < 3; ++r) {
                    if (r == c || (m >> r) & 1u) {
                        continue;
                    }
                    const size_t k = static_cast<size_t>(c * 3 + r);
                    for (int scale = 0; scale < kScales; ++scale) {
                        const double d = sample(denScale[static_cast<size_t>(scale)][k]);
                        if (d >= kMinDensity[scale]) {
                            ratios[k] = sample(numScale[static_cast<size_t>(scale)][k]) / d;
                            break;
                        }
                    }
                    if (ratios[k] > 1.0) {
                        keep[r] = std::min(keep[r], 1.0 / std::sqrt(ratios[k]));
                    }
                }
            }
            double v[3];
            for (int r = 0; r < 3; ++r) {
                const double own = rgb[b * 3 + static_cast<size_t>(r)];
                const double base = smooth[b * 3 + static_cast<size_t>(r)];
                v[r] = base + keep[r] * (own - base);
            }
            for (int c = 0; c < 3; ++c) {
                if (!((m >> c) & 1u)) {
                    continue;
                }
                double sum = 0.0;
                double weight = 0.0;
                for (int r = 0; r < 3; ++r) {
                    const double ratio = ratios[c * 3 + r];
                    if (ratio <= 0.0) {
                        continue; // Clipped too, or no measured colour anywhere near
                    }
                    // Weighted by the reference level: the brighter channel is
                    // the less noisy guide.
                    const double w = std::max(v[r], 0.0);
                    sum += w * v[r] * ratio;
                    weight += w;
                    reference[b * 3 + static_cast<size_t>(r)] = static_cast<float>(v[r]);
                }
                if (weight > 0.0) {
                    estimate[b * 3 + static_cast<size_t>(c)] = static_cast<float>(sum / weight);
                }
            }
        }
    });

    // A clipped photosite saw at least its clip level, but clamping each
    // estimate to it would leave the rebuilt channel flat wherever the measured
    // colour puts it just under the clip, while the reference beside it keeps
    // its noise. The demosaic interpolates green from colour ratios and would
    // carry that noise, several times over, into the flat channel, then into
    // blue: specks of no blue at all. So the estimate keeps the proportions of
    // its reference, and is raised as a whole wherever its local mean falls
    // under the clip.
    constexpr double kLiftSigma = 2.0; // in blocks
    constexpr double kMinUnderClip = 0.5;
    for (int c = 0; c < 3; ++c) {
        std::vector<double> mean(blocks, 0.0);
        std::vector<double> mass(blocks, 0.0);
        bool used = false;
        for (size_t b = 0; b < blocks; ++b) {
            const float e = estimate[b * 3 + static_cast<size_t>(c)];
            if (e > 0.0f) {
                mean[b] = e;
                mass[b] = 1.0;
                used = true;
            }
        }
        if (!used) {
            continue;
        }
        blurGrid(mean, bw, bh, kLiftSigma);
        blurGrid(mass, bw, bh, kLiftSigma);
        const double floorLevel = clipLevel[static_cast<size_t>(c)];
        superccd::parallel::forRows(bh, 32, [&](int by, unsigned) {
            for (int bx = 0; bx < bw; ++bx) {
                const size_t b = static_cast<size_t>(by) * bw + bx;
                float &e = estimate[b * 3 + static_cast<size_t>(c)];
                if (e <= 0.0f || mass[b] <= 0.0) {
                    continue;
                }
                const double local = mean[b] / mass[b];
                const double lift = local > 0.0 ? std::max(1.0, floorLevel / local) : 1.0;
                e = static_cast<float>(std::clamp(e * lift, kMinUnderClip * floorLevel,
                                                  kMaxOverClip * floorLevel));
            }
        });
    }

    superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
        const int by = std::min(i / 2, bh - 1);
        for (int j = 0; j < kCfaWidth; ++j) {
            const size_t site = static_cast<size_t>(i) * kCfaWidth + j;
            const int bx = std::min(j / 2, bw - 1);
            const size_t slot = (static_cast<size_t>(by) * bw + bx) * 3 +
                                static_cast<size_t>(cfaColor(i, j));
            if (!clipped[site]) {
                // A reference photosite moves with its smoothed block value.
                if (reference[slot] >= 0.0f) {
                    cfa[site] += reference[slot] - rgb[slot];
                }
                continue;
            }
            const float value = estimate[slot];
            if (value > 0.0f) {
                cfa[site] = value;
                clipped[site] = 0;
            }
        }
    });
}

// clip holds the level, per colour, where the data stops recording (camera
// RGB). A photosite at that level only says the light was at least that much.
// Clipped photosites are first rebuilt from the colours that did not clip
// (rebuildClippedCfa). Those that cannot be (all three colours clipped) are
// capped at the lowest white-balanced clip level: after white balance the
// clipped red and blue land above the clipped green (by the multipliers, about
// 2x), which would turn a clipped white highlight magenta and let the demosaic
// spread that colour onto its edge. Photosites below their clip level are not
// touched.
//
// rawClipped, when given, flags the photosites that clipped in the raw data.
// They count as clipped as long as they still read near their clip (defect
// removal may have replaced a hot one by its neighbours since).
void balanceCfa(std::vector<float> &cfa,
                const std::array<double, 3> &multipliers,
                const std::array<double, 3> &clip,
                const std::vector<uint8_t> *rawClipped = nullptr)
{
    constexpr double kRawClipFloor = 0.9;
    double cap = 1.0e30;
    for (size_t c = 0; c < 3; ++c) {
        cap = std::min(cap, clip[c] * multipliers[c]);
    }
    std::vector<uint8_t> clipped(cfa.size(), 0);
    superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
        float *row = cfa.data() + static_cast<size_t>(i) * kCfaWidth;
        uint8_t *flags = clipped.data() + static_cast<size_t>(i) * kCfaWidth;
        for (int j = 0; j < kCfaWidth; ++j) {
            const size_t color = static_cast<size_t>(cfaColor(i, j));
            const double value = row[j];
            const bool raw = rawClipped != nullptr &&
                (*rawClipped)[static_cast<size_t>(i) * kCfaWidth + j] != 0;
            if (value >= 0.998 * clip[color] || (raw && value >= kRawClipFloor * clip[color])) {
                flags[j] = 1;
            }
            row[j] = static_cast<float>(value * multipliers[color]);
        }
    });
    // The sensor saturates softly: inside a clipped area some photosites read
    // a little under the clip (0.91 to 0.997 of it on a dusk sky). Left as they
    // are, they stay at about the clip while everything around them is rebuilt
    // from its reference, and show as specks that no noise reduction removes
    // (they are not noise, but a break in the colour ratios). A photosite that
    // close to its clip with most of its same-colour neighbours clipped is
    // rebuilt with them.
    constexpr double kJoinLevel = 0.9;
    constexpr int kMostNeighbours = 5; // of the 8 same-colour neighbours
    std::vector<uint8_t> joined(cfa.size(), 0);
    superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
        for (int j = 0; j < kCfaWidth; ++j) {
            const size_t site = static_cast<size_t>(i) * kCfaWidth + j;
            if (clipped[site]) {
                continue;
            }
            const size_t color = static_cast<size_t>(cfaColor(i, j));
            if (cfa[site] < kJoinLevel * clip[color] * multipliers[color]) {
                continue;
            }
            int neighbours = 0;
            for (int dy = -2; dy <= 2; dy += 2) {
                for (int dx = -2; dx <= 2; dx += 2) {
                    const int y = i + dy;
                    const int x = j + dx;
                    if ((dy != 0 || dx != 0) && y >= 0 && y < kCfaHeight && x >= 0 && x < kCfaWidth &&
                        clipped[static_cast<size_t>(y) * kCfaWidth + x]) {
                        ++neighbours;
                    }
                }
            }
            joined[site] = neighbours >= kMostNeighbours ? 1 : 0;
        }
    });
    for (size_t site = 0; site < cfa.size(); ++site) {
        clipped[site] |= joined[site];
    }
    rebuildClippedCfa(cfa, clipped, balancedClip(clip, multipliers));
    superccd::parallel::forRows(kCfaHeight, 32, [&](int i, unsigned) {
        float *row = cfa.data() + static_cast<size_t>(i) * kCfaWidth;
        const uint8_t *flags = clipped.data() + static_cast<size_t>(i) * kCfaWidth;
        for (int j = 0; j < kCfaWidth; ++j) {
            if (flags[j]) {
                row[j] = std::min(row[j], static_cast<float>(cap));
            }
        }
    });
}

// The level a demosaic of cfa must reach: at least floor, and every rebuilt
// highlight above it.
double cfaRange(const std::vector<float> &cfa, double floor)
{
    float highest = 0.0f;
    for (float value : cfa) {
        highest = std::max(highest, value);
    }
    return std::max(floor, static_cast<double>(highest));
}

// After rebuildClippedCfa the data runs past the clip levels, so the peak follows
// it. The renderer's own per-pixel highlight repair is turned off (ceiling out
// of reach): it judges clipping by level alone, and on rebuilt highlights it
// would take two channels over their old clip for a cyan lamp and fade the
// rebuilt sunset colour toward white.
void finishHighlights(DevelopResult &result, const std::array<double, 3> &clip)
{
    for (size_t c = 0; c < 3; ++c) {
        result.recorded[c] = static_cast<float>(clip[c]);
    }
    float highest = 0.0f;
    for (float value : result.rgb) {
        highest = std::max(highest, value);
    }
    result.peak = std::max(result.peak, static_cast<double>(highest));
    result.ceiling = {1.0e9f, 1.0e9f, 1.0e9f};
}

void unbalanceRgb(std::vector<float> &rgb, const std::array<double, 3> &multipliers)
{
    const float inverse[3] = {static_cast<float>(1.0 / multipliers[0]),
                              static_cast<float>(1.0 / multipliers[1]),
                              static_cast<float>(1.0 / multipliers[2])};
    superccd::parallel::forRanges(0, rgb.size() / 3, 65536, [&](size_t begin, size_t end, unsigned) {
        for (size_t i = begin; i < end; ++i) {
            rgb[i * 3 + 0] *= inverse[0];
            rgb[i * 3 + 1] *= inverse[1];
            rgb[i * 3 + 2] *= inverse[2];
        }
    });
}

} // namespace

bool developCapture(const Capture &capture,
                    const DevelopOptions &options,
                    DevelopResult &result,
                    QString &error)
{
    result = DevelopResult{};
    result.mode = chooseMergeMode(capture, options.useBothSets);
    StageTimer timer;
    const std::array<double, 3> multipliers = whiteBalance(capture);
    const double strongest = std::max({multipliers[0], multipliers[1], multipliers[2]});

    if (result.mode == MergeMode::DynamicRange) {
        // The merge itself works in camera RGB, where clipping is per channel.
        std::vector<float> merged;
        std::vector<uint8_t> mergedClipped;
        mergeDynamicRangeCfa(capture, options, merged, result, &mergedClipped);
        equilibrateGreens(merged);
        // Clipped only where the shorter .AM exposure clipped as well.
        const std::array<double, 3> clip = {
            1.0 / capture.mainGain[0], 1.0 / capture.mainGain[1], 1.0 / capture.mainGain[2]};
        balanceCfa(merged, multipliers, clip, &mergedClipped);
        if (!demosaicNormalized(merged, cfaRange(merged, result.peak * strongest), result.rgb, error)) {
            return false;
        }
        unbalanceRgb(result.rgb, multipliers);
        result.width = kCfaWidth;
        result.height = kCfaHeight;
        finishHighlights(result, clip);
        return true;
    }

    std::vector<uint8_t> subClipped;
    std::vector<uint8_t> mainClipped;
    std::vector<float> subCfa = normalizedCfa(capture.samples, capture.black, capture.parityGain,
                                              referenceRange(capture), &subClipped);
    std::vector<float> mainCfa;
    if (result.mode != MergeMode::SingleSet) {
        mainCfa = normalizedCfa(capture.mainSamples, capture.mainBlack, mainResponse(capture), referenceRange(capture),
                                &mainClipped);
        const std::vector<float> subReference = subCfa;
        result.repairedPhotosites = removeDefects(capture, options, 0, subCfa, &mainCfa);
        result.repairedPhotosites += removeDefects(capture, options, 1, mainCfa, &subReference);
    } else {
        result.repairedPhotosites = removeDefects(capture, options, 0, subCfa, nullptr);
    }
    equilibrateGreens(subCfa);
    const std::array<double, 3> subClip = {1.0, 1.0, 1.0};
    balanceCfa(subCfa, multipliers, subClip, &subClipped);
    const double subRange = cfaRange(subCfa, strongest);
    std::vector<float> subRgb;
    if (result.mode == MergeMode::SingleSet) {
        if (!demosaicNormalized(subCfa, subRange, subRgb, error)) {
            return false;
        }
        unbalanceRgb(subRgb, multipliers);
        result.rgb = std::move(subRgb);
        result.width = kCfaWidth;
        result.height = kCfaHeight;
        finishHighlights(result, subClip);
        return true;
    }

    equilibrateGreens(mainCfa);
    const std::array<double, 3> mainClip = {
        1.0 / capture.mainGain[0], 1.0 / capture.mainGain[1], 1.0 / capture.mainGain[2]};
    balanceCfa(mainCfa, multipliers, mainClip, &mainClipped);
    timer.mark("normalize + green equilibration");
    std::vector<float> mainRgb;
    QString mainError;
    double mainRange = 1.0;
    for (size_t c = 0; c < 3; ++c) {
        mainRange = std::max(mainRange, multipliers[c] / capture.mainGain[c]);
    }
    mainRange = cfaRange(mainCfa, mainRange);
    std::future<bool> mainDone = std::async(std::launch::async, [&]() {
        return demosaicNormalized(mainCfa, mainRange, mainRgb, mainError);
    });
    const bool subOk = demosaicNormalized(subCfa, subRange, subRgb, error);
    const bool mainOk = mainDone.get();
    if (!subOk) {
        return false;
    }
    if (!mainOk) {
        error = mainError;
        return false;
    }
    timer.mark("AMaZE x2 (parallel)");
    if (options.jointDemosaic) {
        // Green clips at 1.0 in both sets (white-balanced, green multiplier 1).
        const float greenClip = static_cast<float>(
            std::min(1.0, 1.0 / capture.mainGain[1]) * multipliers[1]);
        // Noise in these white-balanced units, for the colour-edge test: read
        // noise from the masked columns, shot noise for ~0.5 e-/ADU at ISO 100,
        // both scaled by the largest white-balance multiplier.
        const double range = referenceRange(capture);
        const double iso = capture.metadata.iso > 0 ? capture.metadata.iso : 100.0;
        const double readNoise = capture.blackNoise / range * strongest;
        const double shotNoise = 2.0 * (iso / 100.0) / range * strongest;
        mergeSetsJoint(subCfa, mainCfa, subRgb, mainRgb, result.rgb, result.width, result.height,
                       greenClip, readNoise, shotNoise);
        timer.mark("joint: 12 MP resampling (Lanczos-6)");
    } else {
        mergeSets(subRgb, mainRgb, result.rgb, result.width, result.height);
    }
    unbalanceRgb(result.rgb, multipliers);
    finishHighlights(result, {std::min(subClip[0], mainClip[0]), std::min(subClip[1], mainClip[1]),
                              std::min(subClip[2], mainClip[2])});
    return true;
}

int dynamicRangePercent(const JpegInfo &info)
{
    return info.developmentDynamicRange > 0 ? info.developmentDynamicRange
                                            : info.autoDynamicRange;
}

// Names follow the camera menus. B&W is recorded in the color (saturation) field
// rather than as a film mode.
QString filmModeName(const JpegInfo &info)
{
    switch (info.saturation) {
    case 0x300: return QStringLiteral("B&W");
    case 0x301: return QStringLiteral("B&W Red Filter");
    case 0x302: return QStringLiteral("B&W Yellow Filter");
    case 0x303: return QStringLiteral("B&W Green Filter");
    case 0x310: return QStringLiteral("B&W Sepia");
    default: break;
    }
    switch (info.filmMode) {
    case -1: return QString();
    case 0x000: return QStringLiteral("Provia");
    case 0x100: return QStringLiteral("Studio Portrait");
    case 0x110: return QStringLiteral("Studio Portrait Enhanced Saturation");
    case 0x120: return QStringLiteral("Astia");
    case 0x130: return QStringLiteral("Studio Portrait Increased Sharpness");
    case 0x200: return QStringLiteral("Velvia");
    case 0x300: return QStringLiteral("Studio Portrait Ex");
    case 0x400: return QStringLiteral("Velvia");
    default: return QStringLiteral("Film 0x%1").arg(info.filmMode, 0, 16);
    }
}

// The mode the photo was taken in, from the Fuji maker note. EXR shots record
// "Auto" as their picture mode, so the EXR mode is what names them.
QString shootingModeName(const JpegInfo &info)
{
    switch (info.exrMode) {
    case 0x100: return info.exrAuto == 0 ? QStringLiteral("EXR Auto HR") : QStringLiteral("EXR HR");
    case 0x200: return info.exrAuto == 0 ? QStringLiteral("EXR Auto SN") : QStringLiteral("EXR SN");
    case 0x300: return info.exrAuto == 0 ? QStringLiteral("EXR Auto DR") : QStringLiteral("EXR DR");
    default: break;
    }
    switch (info.pictureMode) {
    case 0x0: return QStringLiteral("Auto");
    case 0x1: return QStringLiteral("Portrait");
    case 0x2: return QStringLiteral("Landscape");
    case 0x3: return QStringLiteral("Macro");
    case 0x4: return QStringLiteral("Sports");
    case 0x5: return QStringLiteral("Night Scene");
    case 0x6: return QStringLiteral("Program AE");
    case 0x7: return QStringLiteral("Natural Light");
    case 0x8: return QStringLiteral("Anti-blur");
    case 0x9: return QStringLiteral("Beach & Snow");
    case 0xa: return QStringLiteral("Sunset");
    case 0xb: return QStringLiteral("Museum");
    case 0xc: return QStringLiteral("Party");
    case 0xd: return QStringLiteral("Flower");
    case 0xe: return QStringLiteral("Text");
    case 0xf: return QStringLiteral("Natural Light & Flash");
    case 0x10: return QStringLiteral("Beach");
    case 0x11: return QStringLiteral("Snow");
    case 0x12: return QStringLiteral("Fireworks");
    case 0x13: return QStringLiteral("Underwater");
    case 0x14: return QStringLiteral("Portrait (skin)");
    case 0x16: return QStringLiteral("Panorama");
    case 0x17: return QStringLiteral("Night (tripod)");
    case 0x18: return QStringLiteral("Pro Low-light");
    case 0x19: return QStringLiteral("Pro Focus");
    case 0x1a: return QStringLiteral("Portrait 2");
    case 0x1b: return QStringLiteral("Dog Face Detection");
    case 0x1c: return QStringLiteral("Cat Face Detection");
    case 0x100: return QStringLiteral("Aperture Priority");
    case 0x200: return QStringLiteral("Shutter Priority");
    case 0x300: return QStringLiteral("Manual");
    default: return QString();
    }
}

bool parseJpegExif(const QByteArray &jpeg, JpegInfo &info, QString *error)
{
    info = JpegInfo{};
    TiffReader tiff;
    qsizetype tiffOffset = 0;
    if (!openTiff(jpeg, tiff, tiffOffset)) {
        if (error) {
            *error = QStringLiteral("JPEG has no readable EXIF block.");
        }
        return false;
    }

    SuperCCDMetadata &md = info.metadata;
    size_t exifIfd = 0;
    QString modifyDate;
    for (const IfdEntry &entry : readIfd(tiff, tiff.u32(4))) {
        switch (entry.tag) {
        case 0x010F: md.make = asciiValue(tiff, entry); break;
        case 0x0110: md.model = asciiValue(tiff, entry); break;
        case 0x0112: info.orientation = static_cast<int>(numberValue(tiff, entry)); break;
        case 0x0131: md.software = asciiValue(tiff, entry); break;
        case 0x0132: modifyDate = asciiValue(tiff, entry); break;
        case 0x8769: exifIfd = static_cast<size_t>(numberValue(tiff, entry)); break;
        default: break;
        }
    }

    size_t makerNote = 0;
    uint32_t makerNoteLength = 0;
    if (exifIfd != 0) {
        for (const IfdEntry &entry : readIfd(tiff, exifIfd)) {
            switch (entry.tag) {
            case 0x829A: md.shutter = numberValue(tiff, entry); break;
            case 0x829D: md.aperture = numberValue(tiff, entry); break;
            case 0x8827: md.iso = static_cast<int>(numberValue(tiff, entry)); break;
            case 0x9003: md.dateTime = asciiValue(tiff, entry); break;
            case 0x920A: md.focalLength = numberValue(tiff, entry); break;
            case 0xA002: info.imageWidth = static_cast<int>(numberValue(tiff, entry)); break;
            case 0xA003: info.imageHeight = static_cast<int>(numberValue(tiff, entry)); break;
            case 0x927C:
                makerNote = entry.valueOffset;
                makerNoteLength = entry.count;
                break;
            default: break;
            }
        }
    }
    if (md.dateTime.isEmpty()) {
        md.dateTime = modifyDate;
    }

    // Fuji maker note: "FUJIFILM", then a little-endian offset to an IFD whose
    // offsets are relative to the start of the maker note.
    if (makerNote != 0 && makerNoteLength > 12 && tiff.in(makerNote, makerNoteLength) &&
        std::memcmp(tiff.data + makerNote, "FUJIFILM", 8) == 0) {
        TiffReader note;
        note.data = tiff.data + makerNote;
        note.size = makerNoteLength;
        note.littleEndian = true;
        for (const IfdEntry &entry : readIfd(note, note.u32(8))) {
            if (entry.tag == 0x1403) {
                info.developmentDynamicRange = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x140b) {
                info.autoDynamicRange = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x1401) {
                info.filmMode = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x1003) {
                info.saturation = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x1034) {
                info.exrMode = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x1031) {
                info.pictureMode = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x1033) {
                info.exrAuto = static_cast<int>(numberValue(note, entry));
            } else if (entry.tag == 0x0010) {
                info.cameraSerial = asciiValue(note, entry).simplified();
            }
        }
    }

    md.shootingMode = shootingModeName(info);
    md.filmMode = filmModeName(info);
    md.dynamicRangePercent = dynamicRangePercent(info);
    md.dynamicRangeAuto = info.developmentDynamicRange <= 0 && info.autoDynamicRange > 0;
    md.exrDynamicRangeMode = info.exrMode == 0x300;
    md.flip = flipFromOrientation(info.orientation);
    md.hasFlip = md.flip != 0;
    return true;
}

bool retagJpegModel(QByteArray &jpeg, const QByteArray &newModel, QString *error)
{
    TiffReader tiff;
    qsizetype tiffOffset = 0;
    if (!openTiff(jpeg, tiff, tiffOffset)) {
        if (error) {
            *error = QStringLiteral("JPEG has no readable EXIF block.");
        }
        return false;
    }
    for (const IfdEntry &entry : readIfd(tiff, tiff.u32(4))) {
        if (entry.tag != 0x0110 || entry.type != 2) {
            continue;
        }
        if (static_cast<qsizetype>(entry.count) < newModel.size() + 1) {
            if (error) {
                *error = QStringLiteral("The EXIF model field is too short to retag.");
            }
            return false;
        }
        char *value = jpeg.data() + tiffOffset + static_cast<qsizetype>(entry.valueOffset);
        std::memset(value, 0, entry.count);
        std::memcpy(value, newModel.constData(), static_cast<size_t>(newModel.size()));
        return true;
    }
    if (error) {
        *error = QStringLiteral("The JPEG EXIF has no camera model.");
    }
    return false;
}

namespace {

// The embedded JPEG of a RAF (offset and length at 0x54 / 0x58).
QByteArray readRafJpeg(QFile &file)
{
    if (!file.seek(0)) {
        return QByteArray();
    }
    const QByteArray head = file.read(0x94);
    if (head.size() < 0x94) {
        return QByteArray();
    }
    const auto *bytes = reinterpret_cast<const uchar *>(head.constData());
    const quint32 offset = qFromBigEndian<quint32>(bytes + 0x54);
    const quint32 length = qFromBigEndian<quint32>(bytes + 0x58);
    if (length == 0 || offset + static_cast<qint64>(length) > file.size() || !file.seek(offset)) {
        return QByteArray();
    }
    return file.read(length);
}

// Tag value from a RAF CFA header (big-endian count, then tag/length/data).
QByteArray rafTag(const QByteArray &header, uint16_t tag)
{
    const auto *bytes = reinterpret_cast<const uchar *>(header.constData());
    if (header.size() < 4) {
        return QByteArray();
    }
    const quint32 count = qFromBigEndian<quint32>(bytes);
    qsizetype at = 4;
    for (quint32 i = 0; i < count && at + 4 <= header.size(); ++i) {
        const quint16 current = qFromBigEndian<quint16>(bytes + at);
        const quint16 length = qFromBigEndian<quint16>(bytes + at + 2);
        if (at + 4 + length > header.size()) {
            break;
        }
        if (current == tag) {
            return header.mid(at + 4, length);
        }
        at += 4 + length;
    }
    return QByteArray();
}

// One CFA slot of an S200EXR RAF, put back in dump geometry: frame row y is
// dump row y + 22 (how writeRaf places it, and where a camera S200EXR frame
// lines up with the dump). Dump row 2150 is outside the frame and repeats row
// 2148, which has the same CFA phase.
bool readRafSlot(QFile &file,
                 quint32 headerOffset,
                 quint32 headerLength,
                 quint32 dataOffset,
                 quint32 dataLength,
                 bool littleEndian,
                 std::vector<uint16_t> &samples,
                 std::array<double, 4> &black,
                 QByteArray &header)
{
    constexpr int kRowShift = 22;
    constexpr int kFrameHeight = 2128;
    if (dataLength != static_cast<quint32>(kDumpWidth) * kFrameHeight * 2 || headerLength > 1 << 20) {
        return false;
    }
    if (!file.seek(headerOffset)) {
        return false;
    }
    header = file.read(headerLength);
    if (!file.seek(dataOffset)) {
        return false;
    }
    const QByteArray data = file.read(dataLength);
    if (data.size() != static_cast<qsizetype>(dataLength)) {
        return false;
    }
    samples.assign(static_cast<size_t>(kDumpWidth) * kDumpHeight, 0);
    const auto *pixels = reinterpret_cast<const uchar *>(data.constData());
    for (int y = 0; y < kFrameHeight; ++y) {
        uint16_t *target = samples.data() + static_cast<size_t>(y + kRowShift) * kDumpWidth;
        const uchar *source = pixels + static_cast<size_t>(y) * kDumpWidth * 2;
        for (int x = 0; x < kDumpWidth; ++x) {
            target[x] = littleEndian ? qFromLittleEndian<quint16>(source + x * 2)
                                     : qFromBigEndian<quint16>(source + x * 2);
        }
    }
    std::copy_n(samples.data() + static_cast<size_t>(2148) * kDumpWidth, kDumpWidth,
                samples.data() + static_cast<size_t>(2150) * kDumpWidth);

    // Black levels G R G B (twice), in frame order; frame parity = dump parity.
    const QByteArray levels = rafTag(header, 0x4000);
    if (levels.size() >= 8) {
        const auto *v = reinterpret_cast<const uchar *>(levels.constData());
        const int quads = levels.size() >= 16 ? 2 : 1;
        std::array<double, 4> sum = {0, 0, 0, 0};
        for (int q = 0; q < quads; ++q) {
            const uchar *base = v + q * 8;
            sum[1] += qFromBigEndian<quint16>(base + 0); // G on R rows
            sum[0] += qFromBigEndian<quint16>(base + 2); // R
            sum[2] += qFromBigEndian<quint16>(base + 4); // G on B rows
            sum[3] += qFromBigEndian<quint16>(base + 6); // B
        }
        for (size_t c = 0; c < 4; ++c) {
            black[c] = sum[c] / quads;
        }
    }
    return true;
}

// Fills everything that comes from the camera JPEG of the shot, and the
// metadata, once the pixel sets are in place.
void finishCapture(Capture &loaded, const QByteArray &jpeg)
{
    QImage jpegImage;
    if (!jpeg.isEmpty()) {
        loaded.hasJpeg = parseJpegExif(jpeg, loaded.jpeg, nullptr);
        jpegImage = readScaledJpeg(jpeg, kCfaWidth / 2);
        if (!jpegImage.isNull()) {
            matchJpeg(loaded, jpegImage);
        }
    }
    if (!loaded.baselineFromJpeg) {
        // The camera exposes DR200 one stop and DR400 two stops under, then
        // brightens the JPEG. At DR100 its rendering sits about 0.2 EV above
        // the app's base curve.
        // When the camera chose the setting, it is only in the auto field.
        const int dynamicRange = std::max(100, dynamicRangePercent(loaded.jpeg));
        loaded.baselineEv = 0.2 + std::log2(dynamicRange / 100.0);
    }

    SuperCCDMetadata &md = loaded.metadata;
    if (loaded.hasJpeg) {
        md = loaded.jpeg.metadata;
    }
    if (md.make.isEmpty()) {
        md.make = QStringLiteral("FUJIFILM");
    }
    // A RAF exported from an F200EXR dump says S200EXR in its model tag (for the
    // converters' colour profile) and keeps the real camera in Software.
    if (md.model.isEmpty() || md.software.contains(QLatin1String("F200EXR"))) {
        md.model = QStringLiteral("FinePix F200EXR");
    }
    md.whiteLevel = kWhiteLevel;
    md.blackLevels = cfaBlackLevels(loaded);
    md.hasBlackLevels = true;
    md.asShotNeutral = loaded.neutral;
    md.hasAsShotNeutral = true;
    md.colorMatrix1 = kS200ExrColorMatrix;
    md.hasColorMatrix1 = true;
    md.baselineExposure = loaded.baselineEv;
    md.hasBaselineExposure = true;
    md.fujiWidth = 0;
    if (!jpegImage.isNull()) {
        md.embeddedThumbnail = jpegImage;
    }
    loaded.valid = true;
}

bool loadRafCapture(const QString &path, Capture &loaded, QString &error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = QStringLiteral("Unable to open %1").arg(path);
        return false;
    }
    const QByteArray head = file.read(0x94);
    if (head.size() < 0x94) {
        error = QStringLiteral("RAF header is truncated.");
        return false;
    }
    const auto *bytes = reinterpret_cast<const uchar *>(head.constData());
    const auto be32 = [&](int at) { return qFromBigEndian<quint32>(bytes + at); };
    const QByteArray jpeg = readRafJpeg(file);
    loaded.embeddedJpeg = jpeg;

    // Pixel data follows the byte order of the embedded EXIF.
    TiffReader exif;
    qsizetype exifOffset = 0;
    const bool littleEndian = !openTiff(jpeg, exif, exifOffset) || exif.littleEndian;

    // Slot 1 holds the down-right pixel set (.AM), slot 2 the up-left set (.RAW).
    std::vector<uint16_t> slot1;
    std::vector<uint16_t> slot2;
    std::array<double, 4> black1 = {512, 512, 512, 512};
    std::array<double, 4> black2 = black1;
    QByteArray header1;
    QByteArray header2;
    if (!readRafSlot(file, be32(0x5C), be32(0x60), be32(0x64), be32(0x68), littleEndian, slot1, black1, header1)) {
        error = QStringLiteral("RAF has no S200EXR-sized CFA data.");
        return false;
    }
    const bool hasSlot2 = be32(0x78) != 0 &&
        readRafSlot(file, be32(0x78), be32(0x7C), be32(0x80), be32(0x84), littleEndian, slot2, black2, header2);

    double noise = 0.0;
    std::array<double, 4> measured {};
    const bool twoSets = hasSlot2 && slot1 != slot2;
    loaded.samples = twoSets ? std::move(slot2) : std::move(slot1);
    loaded.black = twoSets ? black2 : black1;
    // Black and read noise from the masked columns when the file kept them, as
    // RAFs exported from dumps do; the header holds only whole ADU. Camera
    // S200EXR files store zeros there, and keep the header value.
    measureBlack(loaded.samples, measured, noise);
    loaded.blackNoise = noise >= 1.0 ? noise : 20.0;
    if (noise >= 1.0) {
        loaded.black = measured;
    }
    loaded.parityGain[2] = balanceGreens(loaded.samples, loaded.black);
    if (twoSets) {
        loaded.mainSamples = std::move(slot1);
        loaded.mainBlack = black1;
        measureBlack(loaded.mainSamples, measured, noise);
        loaded.mainBlackNoise = noise >= 1.0 ? noise : 20.0;
        if (noise >= 1.0) {
            loaded.mainBlack = measured; // Masked columns kept: same black as the dump
        }
        // After both blacks are final: level of .AM against .RAW from the image.
        loaded.mainGain = fitMainToSub(loaded.samples, loaded.black, loaded.mainSamples,
                                       loaded.mainBlack, &loaded.mainParityGain);
        loaded.hasMain = true;
        loaded.mainPath = path;
    }

    // White balance as written in the RAF, used when the JPEG gives none.
    const QByteArray levels = rafTag(header1, 0x2FF0);
    if (levels.size() >= 8) {
        const auto *v = reinterpret_cast<const uchar *>(levels.constData());
        const double green = qFromBigEndian<quint16>(v);
        const double red = qFromBigEndian<quint16>(v + 2);
        const double blue = qFromBigEndian<quint16>(v + 6);
        if (green > 0 && red > 0 && blue > 0) {
            loaded.neutral = {green / red, 1.0, green / blue};
        }
    }
    finishCapture(loaded, jpeg);
    return true;
}

} // namespace

bool isS200ExrRaf(const QString &path)
{
    if (QFileInfo(path).suffix().compare(QLatin1String("raf"), Qt::CaseInsensitive) != 0) {
        return false;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray head = file.read(0x40);
    return head.size() == 0x40 && head.startsWith("FUJIFILMCCD-RAW ") &&
        (head.mid(0x1C, 15) == "FinePix S200EXR" || head.mid(0x1C, 15) == "FinePix S205EXR");
}

bool readListInfo(const QString &rawPath,
                  SuperCCDMetadata &metadata,
                  QImage *thumbnail,
                  QString *error)
{
    metadata = SuperCCDMetadata{};
    metadata.make = QStringLiteral("FUJIFILM");
    metadata.model = QStringLiteral("FinePix F200EXR");
    QByteArray jpeg;
    if (isS200ExrRaf(rawPath)) {
        QFile file(rawPath);
        if (file.open(QIODevice::ReadOnly)) {
            jpeg = readRafJpeg(file);
        }
    } else {
        const QString jpegPath = findCompanionJpeg(rawPath);
        QFile file(jpegPath);
        if (!jpegPath.isEmpty() && file.open(QIODevice::ReadOnly)) {
            jpeg = file.readAll();
        }
    }
    if (jpeg.isEmpty()) {
        if (error) {
            *error = QStringLiteral("No camera JPEG found for this file.");
        }
        return false;
    }
    JpegInfo info;
    if (parseJpegExif(jpeg, info, error)) {
        metadata = info.metadata;
        if (metadata.software.contains(QLatin1String("F200EXR"))) {
            metadata.model = QStringLiteral("FinePix F200EXR");
        }
    }
    if (thumbnail) {
        *thumbnail = readScaledJpeg(jpeg, 320);
    }
    return true;
}

bool loadCapture(const QString &rawPath, Capture &capture, QString &error)
{
    Capture loaded;
    const QFileInfo info(rawPath);
    loaded.inputPath = rawPath;
    loaded.lastModifiedUtc = info.lastModified().toUTC();
    loaded.fileSize = info.size();

    if (isS200ExrRaf(rawPath)) {
        if (!loadRafCapture(rawPath, loaded, error)) {
            return false;
        }
        capture = std::move(loaded);
        return true;
    }

    if (info.size() != kDumpBytes && !isSnDump(rawPath)) {
        error = QStringLiteral("Not an F200EXR RAW dump (expected %1 bytes).").arg(kDumpBytes);
        return false;
    }
    StageTimer timer;
    if (!readDump(rawPath, loaded.samples, error)) {
        return false;
    }
    measureBlack(loaded.samples, loaded.black, loaded.blackNoise);
    timer.mark("load: read .RAW + black");
    loaded.parityGain[2] = balanceGreens(loaded.samples, loaded.black);

    // The second pixel set, when the firmware wrote one.
    // EXR SN has one set only (both averaged in camera); for a .RAW, the second
    // set is the .AM one number before it.
    loaded.mainPath = isSnDump(rawPath) ? QString() : findCompanionMain(rawPath);
    if (!loaded.mainPath.isEmpty()) {
        QString mainError;
        if (readDump(loaded.mainPath, loaded.mainSamples, mainError)) {
            measureBlack(loaded.mainSamples, loaded.mainBlack, loaded.mainBlackNoise);
            loaded.mainGain = fitMainToSub(loaded.samples, loaded.black, loaded.mainSamples,
                                           loaded.mainBlack, &loaded.mainParityGain);
            loaded.hasMain = true;
        } else {
            loaded.mainPath.clear();
            loaded.mainSamples.clear();
        }
    }

    timer.mark("load: .AM read + fits");
    loaded.jpegPath = findCompanionJpeg(rawPath);
    QByteArray jpeg;
    if (!loaded.jpegPath.isEmpty()) {
        QFile jpegFile(loaded.jpegPath);
        if (jpegFile.open(QIODevice::ReadOnly)) {
            jpeg = jpegFile.readAll();
        }
    }
    finishCapture(loaded, jpeg);
    timer.mark("load: JPEG decode + match");
    capture = std::move(loaded);
    return true;
}

void extractCfa(const Capture &capture, std::vector<uint16_t> &cfa)
{
    extractCfa(capture.samples, cfa);
}

void extractCfa(const std::vector<uint16_t> &samples, std::vector<uint16_t> &cfa)
{
    cfa.resize(static_cast<size_t>(kCfaWidth) * kCfaHeight);
    for (int y = 0; y < kCfaHeight; ++y) {
        const uint16_t *source = samples.data() +
            static_cast<size_t>(kCfaTop + y) * kDumpWidth + kCfaLeft;
        uint16_t *target = cfa.data() + static_cast<size_t>(y) * kCfaWidth;
        for (int x = 0; x < kCfaWidth; ++x) {
            target[x] = std::min(source[x], kWhiteLevel);
        }
    }
}

std::array<double, 4> cfaBlackLevels(const Capture &capture)
{
    return cfaBlackLevels(capture.black);
}

std::array<double, 4> cfaBlackLevels(const std::array<double, 4> &dumpBlack)
{
    std::array<double, 4> levels {};
    for (int row = 0; row < 2; ++row) {
        for (int col = 0; col < 2; ++col) {
            const int parity = ((kCfaTop + row) & 1) * 2 + ((kCfaLeft + col) & 1);
            levels[static_cast<size_t>(row * 2 + col)] = dumpBlack[static_cast<size_t>(parity)];
        }
    }
    return levels;
}

bool writeRaf(const Capture &capture, const QString &outputPath, QString &error)
{
    if (!capture.valid) {
        error = QStringLiteral("No F200EXR capture loaded.");
        return false;
    }
    QByteArray jpeg = capture.embeddedJpeg;
    if (jpeg.isEmpty()) {
        if (capture.jpegPath.isEmpty()) {
            error = QStringLiteral("No companion JPEG found; the RAF needs it for EXIF and preview.");
            return false;
        }
        QFile jpegFile(capture.jpegPath);
        if (!jpegFile.open(QIODevice::ReadOnly)) {
            error = QStringLiteral("Unable to read %1").arg(capture.jpegPath);
            return false;
        }
        jpeg = jpegFile.readAll();
    }
    // LibRaw and other converters take the model from the embedded JPEG's EXIF.
    // The S200EXR model is what gets this sensor its colour profile.
    if (!retagJpegModel(jpeg, QByteArrayLiteral("FinePix S200EXR"), &error)) {
        return false;
    }
    // Uncompressed RAF samples are read in the byte order of the embedded EXIF,
    // which is little-endian in every camera file.
    TiffReader exif;
    qsizetype exifOffset = 0;
    const bool littleEndian = !openTiff(jpeg, exif, exifOffset) || exif.littleEndian;

    // S200EXR frame: 2880 x 2128 with the image in every row. Dump rows 22..2149
    // keep the RGGB phase and put the dump's image area under the frame's crop.
    constexpr int kRowShift = 22;
    constexpr int kFrameHeight = 2128;
    const auto frame = [&](const std::vector<uint16_t> &samples) {
        QByteArray pixels(static_cast<qsizetype>(kDumpWidth) * kFrameHeight * 2, Qt::Uninitialized);
        auto *pixelOut = reinterpret_cast<uchar *>(pixels.data());
        for (int y = 0; y < kFrameHeight; ++y) {
            const uint16_t *source = samples.data() + static_cast<size_t>(kRowShift + y) * kDumpWidth;
            for (int x = 0; x < kDumpWidth; ++x) {
                const uint16_t value = source[x] == 0xFFFF ? 0 : source[x];
                uchar *target = pixelOut + (static_cast<size_t>(y) * kDumpWidth + x) * 2;
                if (littleEndian) {
                    qToLittleEndian<quint16>(value, target);
                } else {
                    qToBigEndian<quint16>(value, target);
                }
            }
        }
        return pixels;
    };
    // Camera S200EXR files hold the down-right pixel set in slot 1 and the
    // up-left set in slot 2. The .AM set is the down-right one, and Lightroom
    // interleaves the two slots into the full EXR lattice.
    //
    // In EXR DR the .AM set is about 2 EV darker and both exposures are kept, in
    // the same order. RawTherapee and superccd read them; Lightroom does not
    // know the exposure split from this header and interleaves them as if they
    // were exposed alike.
    const QByteArray rawFrame = frame(capture.samples);
    const QByteArray mainFrame = capture.hasMain ? frame(capture.mainSamples) : rawFrame;
    const QByteArray &pixels1 = mainFrame;
    const QByteArray &pixels2 = rawFrame;
    const std::array<double, 4> &black1 = capture.hasMain ? capture.mainBlack : capture.black;
    const std::array<double, 4> &black2 = capture.black;

    // CFA header: the complete header of an S200EXR camera file, with this shot's
    // values patched in. A header with only the tags LibRaw reads opens in LibRaw
    // but not in Lightroom, so the full tag set is kept.
    const auto shorts = [](std::initializer_list<int> values) {
        QByteArray data;
        for (int value : values) {
            appendBe16(data, static_cast<uint16_t>(value));
        }
        return data;
    };
    const auto setTag = [](QByteArray &cfaHeader, uint16_t tag, const QByteArray &data) {
        // Records are (tag, length, data) after a big-endian count.
        const auto *bytes = reinterpret_cast<const uchar *>(cfaHeader.constData());
        const uint32_t count = qFromBigEndian<quint32>(bytes);
        qsizetype at = 4;
        for (uint32_t i = 0; i < count && at + 4 <= cfaHeader.size(); ++i) {
            const uint16_t current = qFromBigEndian<quint16>(bytes + at);
            const uint16_t length = qFromBigEndian<quint16>(bytes + at + 2);
            if (current == tag) {
                if (length != data.size()) {
                    return false;
                }
                std::memcpy(cfaHeader.data() + at + 4, data.constData(), length);
                return true;
            }
            at += 4 + length;
        }
        return false;
    };
    // White balance as shot, G R G B, twice (LibRaw averages the pairs).
    constexpr int kGreenLevel = 336;
    const int red = static_cast<int>(std::lround(kGreenLevel / capture.neutral[0]));
    const int blue = static_cast<int>(std::lround(kGreenLevel / capture.neutral[2]));
    // Each slot has its own header, so each set keeps its own black levels.
    const auto cfaHeaderFor = [&](const std::array<double, 4> &dumpBlack, QByteArray &cfaHeader) {
        cfaHeader = QByteArray(reinterpret_cast<const char *>(kS200ExrCfaHeader),
                               static_cast<qsizetype>(sizeof(kS200ExrCfaHeader)));
        // Black levels G R G B in frame order: frame (0,0) is dump parity (0,0).
        const auto black = [&](int parity) {
            return static_cast<int>(std::lround(dumpBlack[static_cast<size_t>(parity)]));
        };
        return setTag(cfaHeader, 0x2FF0,
                      shorts({kGreenLevel, red, kGreenLevel, blue, kGreenLevel, red, kGreenLevel, blue})) &&
            setTag(cfaHeader, 0x4000, shorts({black(1), black(0), black(2), black(3),
                                              black(1), black(0), black(2), black(3)})) &&
            setTag(cfaHeader, 0x9650, shorts({0, 100})); // RawExposureBias 0
    };
    QByteArray cfaHeader1;
    QByteArray cfaHeader2;
    if (!cfaHeaderFor(black1, cfaHeader1) || !cfaHeaderFor(black2, cfaHeader2)) {
        error = QStringLiteral("Internal error: the S200EXR CFA header template is not as expected.");
        return false;
    }
    const QByteArray &cfaHeader = cfaHeader1; // Both have the template's length

    // Layout as written by the camera (and required by Lightroom): header, JPEG,
    // both CFA headers back to back, then both pixel blocks.
    constexpr int kHeaderSize = 0x94;
    constexpr uint32_t kAlign = 16;
    const uint32_t jpegOffset = kHeaderSize;
    const uint32_t header1 = alignUp(jpegOffset + jpeg.size(), kAlign);
    const uint32_t header2 = header1 + static_cast<uint32_t>(cfaHeader.size());
    const uint32_t data1 = alignUp(header2 + cfaHeader.size(), kAlign);
    const uint32_t data2 = data1 + static_cast<uint32_t>(pixels1.size());
    const uint32_t pixelBytes = static_cast<uint32_t>(pixels1.size());

    QByteArray header(kHeaderSize, '\0');
    std::memcpy(header.data(), "FUJIFILMCCD-RAW ", 16);
    std::memcpy(header.data() + 0x10, "0201FF394403", 12); // Format and S200EXR camera ID
    std::memcpy(header.data() + 0x1C, "FinePix S200EXR", 15);
    std::memcpy(header.data() + 0x3C, "0100", 4);
    putBe32(header, 0x54, jpegOffset);
    putBe32(header, 0x58, static_cast<uint32_t>(jpeg.size()));
    putBe32(header, 0x5C, header1);
    putBe32(header, 0x60, static_cast<uint32_t>(cfaHeader.size()));
    putBe32(header, 0x64, data1);
    putBe32(header, 0x68, pixelBytes);
    putBe32(header, 0x70, pixelBytes);
    putBe32(header, 0x78, header2);
    putBe32(header, 0x7C, static_cast<uint32_t>(cfaHeader.size()));
    putBe32(header, 0x80, data2);
    putBe32(header, 0x84, pixelBytes);
    putBe32(header, 0x8C, pixelBytes);

    QSaveFile out(outputPath);
    if (!out.open(QIODevice::WriteOnly)) {
        error = QStringLiteral("Unable to create %1").arg(outputPath);
        return false;
    }
    qint64 written = 0;
    const auto write = [&](const QByteArray &block) {
        if (out.write(block) == block.size()) {
            written += block.size();
            return true;
        }
        return false;
    };
    const auto padTo = [&](uint32_t offset) {
        return write(QByteArray(static_cast<qsizetype>(offset - written), '\0'));
    };
    const bool ok = write(header) && write(jpeg) &&
        padTo(header1) && write(cfaHeader1) && write(cfaHeader2) &&
        padTo(data1) && write(pixels1) && write(pixels2);
    if (!ok || !out.commit()) {
        error = QStringLiteral("Failed writing %1").arg(outputPath);
        return false;
    }
    return true;
}

} // namespace superccd::f200exr
