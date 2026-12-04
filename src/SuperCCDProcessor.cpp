#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "SuperCCDProcessor.h"
#include "AmazeDemosaic.h"
#include "CfaPlaneAlignment.h"
#include "DngWriter.h"
#include "F200ExrRaw.h"
#include "ParallelProcessing.h"
#include "PreviewPixelCorrection.h"
#include "SceneDenoise.h"
#include "SrMerge.h"

#include <libraw/libraw.h>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QImageReader>
#include <QProcess>
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#include <QTextStream>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cstdarg>
#include <climits>
#include <cmath>
#include <algorithm>
#include <array>
#include <future>
#include <limits>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#endif

namespace {
struct PairStats {
    uint64_t count = 0;
    double meanA = 0.0;
    double meanB = 0.0;
    double meanRatio = 0.0;
    double meanAbsDiff = 0.0;
    double corr = 0.0;
};

struct OffsetScore {
    int dx = 0;
    int dy = 0;
    uint64_t count = 0;
    double gain = 1.0;
    double meanRelativeError = 0.0;
    double corr = 0.0;
};

struct LinearShotPlanes {
    std::vector<uint16_t> g1;
    std::vector<uint16_t> r;
    std::vector<uint16_t> b;
    std::vector<uint16_t> g2;
    int width = 0;
    int height = 0;
    int expandedWidth = 0;
};

void populateBasicMetadata(LibRaw &raw, SuperCCDMetadata &metadata)
{
    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.lensModel = QString::fromUtf8(raw.imgdata.lens.Lens).trimmed();
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    metadata.focalLength = raw.imgdata.other.focal_len;
    metadata.fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;
    metadata.flip = raw.imgdata.sizes.flip;
    metadata.hasFlip = (metadata.flip != 0);
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm localTime {};
#ifdef _WIN32
        localtime_s(&localTime, &raw.imgdata.other.timestamp);
#else
        localtime_r(&raw.imgdata.other.timestamp, &localTime);
#endif
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", &localTime);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }
}

#ifdef __APPLE__
CFStringRef createCFString(const QString &value)
{
    return CFStringCreateWithCharacters(kCFAllocatorDefault,
                                        reinterpret_cast<const UniChar *>(value.utf16()),
                                        static_cast<CFIndex>(value.size()));
}

CFURLRef createFileUrl(const QString &path)
{
    const QByteArray utf8Path = QFile::encodeName(path);
    return CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault,
                                                   reinterpret_cast<const UInt8 *>(utf8Path.constData()),
                                                   static_cast<CFIndex>(utf8Path.size()),
                                                   false);
}

void setDictionaryString(CFMutableDictionaryRef dictionary, const CFStringRef key, const QString &value)
{
    const QString trimmed = value.trimmed();
    if (!dictionary || trimmed.isEmpty()) {
        return;
    }
    CFStringRef text = createCFString(trimmed);
    if (!text) {
        return;
    }
    CFDictionarySetValue(dictionary, key, text);
    CFRelease(text);
}

void setDictionaryDouble(CFMutableDictionaryRef dictionary, const CFStringRef key, double value)
{
    if (!dictionary || value <= 0.0) {
        return;
    }
    CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &value);
    if (!number) {
        return;
    }
    CFDictionarySetValue(dictionary, key, number);
    CFRelease(number);
}

void setDictionaryInt(CFMutableDictionaryRef dictionary, const CFStringRef key, int value)
{
    if (!dictionary || value <= 0) {
        return;
    }
    CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
    if (!number) {
        return;
    }
    CFDictionarySetValue(dictionary, key, number);
    CFRelease(number);
}

bool writeImageMetadataWithImageIO(const QString &outputPath,
                                   const SuperCCDMetadata &metadata,
                                   QString *error)
{
    const QString suffix = QFileInfo(outputPath).suffix().toLower();
    const bool isJpeg = (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg"));
    const bool isTiff = (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff"));
    if (!isJpeg && !isTiff) {
        return false;
    }

    CFURLRef sourceUrl = createFileUrl(outputPath);
    if (!sourceUrl) {
        if (error) *error = QStringLiteral("Could not create ImageIO source URL.");
        return false;
    }

    CGImageSourceRef source = CGImageSourceCreateWithURL(sourceUrl, nullptr);
    if (!source) {
        CFRelease(sourceUrl);
        if (error) *error = QStringLiteral("Could not open image for ImageIO metadata update.");
        return false;
    }

    CFTypeRef sourceType = CGImageSourceGetType(source);
    if (!sourceType) {
        CFRelease(source);
        CFRelease(sourceUrl);
        if (error) *error = QStringLiteral("Could not determine image type.");
        return false;
    }

    CFDictionaryRef existingProperties = CGImageSourceCopyPropertiesAtIndex(source, 0, nullptr);
    CFMutableDictionaryRef properties = existingProperties
        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, existingProperties)
        : CFDictionaryCreateMutable(kCFAllocatorDefault,
                                    0,
                                    &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);

    CFDictionaryRef existingExif = existingProperties
        ? static_cast<CFDictionaryRef>(CFDictionaryGetValue(existingProperties, kCGImagePropertyExifDictionary))
        : nullptr;
    CFMutableDictionaryRef exifDictionary = existingExif
        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, existingExif)
        : CFDictionaryCreateMutable(kCFAllocatorDefault,
                                    0,
                                    &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);

    CFDictionaryRef existingTiff = existingProperties
        ? static_cast<CFDictionaryRef>(CFDictionaryGetValue(existingProperties, kCGImagePropertyTIFFDictionary))
        : nullptr;
    CFMutableDictionaryRef tiffDictionary = existingTiff
        ? CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, existingTiff)
        : CFDictionaryCreateMutable(kCFAllocatorDefault,
                                    0,
                                    &kCFTypeDictionaryKeyCallBacks,
                                    &kCFTypeDictionaryValueCallBacks);

    setDictionaryString(tiffDictionary, kCGImagePropertyTIFFMake, metadata.make);
    setDictionaryString(tiffDictionary, kCGImagePropertyTIFFModel, metadata.model);
    setDictionaryString(tiffDictionary, kCGImagePropertyTIFFSoftware, metadata.software);
    setDictionaryString(tiffDictionary, kCGImagePropertyTIFFDateTime, metadata.dateTime);

    setDictionaryString(exifDictionary, kCGImagePropertyExifLensModel, metadata.lensModel);
    setDictionaryDouble(exifDictionary, kCGImagePropertyExifFocalLength, metadata.focalLength);
    setDictionaryDouble(exifDictionary, kCGImagePropertyExifFNumber, metadata.aperture);
    setDictionaryDouble(exifDictionary, kCGImagePropertyExifExposureTime, metadata.shutter);
    setDictionaryString(exifDictionary, kCGImagePropertyExifDateTimeOriginal, metadata.dateTime);
    setDictionaryString(exifDictionary, kCGImagePropertyExifDateTimeDigitized, metadata.dateTime);

    if (metadata.iso > 0) {
        CFMutableArrayRef isoArray = CFArrayCreateMutable(kCFAllocatorDefault, 1, &kCFTypeArrayCallBacks);
        if (isoArray) {
            CFNumberRef isoNumber = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &metadata.iso);
            if (isoNumber) {
                CFArrayAppendValue(isoArray, isoNumber);
                CFDictionarySetValue(exifDictionary, kCGImagePropertyExifISOSpeedRatings, isoArray);
                CFRelease(isoNumber);
            }
            CFRelease(isoArray);
        }
        setDictionaryInt(exifDictionary, kCGImagePropertyExifISOSpeed, metadata.iso);
        setDictionaryInt(exifDictionary, kCGImagePropertyExifSensitivityType, 3);
    }

    CFDictionarySetValue(properties, kCGImagePropertyExifDictionary, exifDictionary);
    CFDictionarySetValue(properties, kCGImagePropertyTIFFDictionary, tiffDictionary);

    const QString tempPath = outputPath + QStringLiteral(".metadata_tmp");
    QFile::remove(tempPath);
    CFURLRef destinationUrl = createFileUrl(tempPath);
    if (!destinationUrl) {
        if (error) *error = QStringLiteral("Could not create ImageIO destination URL.");
        CFRelease(tiffDictionary);
        CFRelease(exifDictionary);
        CFRelease(properties);
        if (existingProperties) CFRelease(existingProperties);
        CFRelease(source);
        CFRelease(sourceUrl);
        return false;
    }

    CGImageDestinationRef destination = CGImageDestinationCreateWithURL(destinationUrl,
                                                                        static_cast<CFStringRef>(sourceType),
                                                                        1,
                                                                        nullptr);
    if (!destination) {
        if (error) *error = QStringLiteral("Could not create ImageIO destination.");
        CFRelease(destinationUrl);
        CFRelease(tiffDictionary);
        CFRelease(exifDictionary);
        CFRelease(properties);
        if (existingProperties) CFRelease(existingProperties);
        CFRelease(source);
        CFRelease(sourceUrl);
        return false;
    }

    CGImageDestinationAddImageFromSource(destination, source, 0, properties);
    const bool finalized = CGImageDestinationFinalize(destination);

    CFRelease(destination);
    CFRelease(destinationUrl);
    CFRelease(tiffDictionary);
    CFRelease(exifDictionary);
    CFRelease(properties);
    if (existingProperties) CFRelease(existingProperties);
    CFRelease(source);
    CFRelease(sourceUrl);

    if (!finalized) {
        QFile::remove(tempPath);
        if (error) *error = QStringLiteral("ImageIO could not finalize metadata update.");
        return false;
    }

    if (!QFile::remove(outputPath) || !QFile::rename(tempPath, outputPath)) {
        QFile::remove(tempPath);
        if (error) *error = QStringLiteral("Could not replace image after metadata update.");
        return false;
    }

    return true;
}
#endif

void logProcessing(const char *format, ...)
{
    static std::mutex logMutex;
    const std::lock_guard<std::mutex> lock(logMutex);

    va_list args;
    va_start(args, format);
    time_t t = time(NULL);
    char timestr[32];
    struct tm localTime {};
#ifdef _WIN32
    localtime_s(&localTime, &t);
#else
    localtime_r(&t, &localTime);
#endif
    strftime(timestr, sizeof(timestr), "%Y-%m-%dT%H:%M:%S", &localTime);
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dir.isEmpty()) {
        dir = QDir::homePath();
    }
    QDir d(dir);
    if (!d.exists()) {
        d.mkpath(dir);
    }
    const QString logPath = d.filePath(QStringLiteral("processing.log"));
    FILE *f = fopen(logPath.toUtf8().constData(), "a");
    if (f) {
        fprintf(f, "%s - ", timestr);
        vfprintf(f, format, args);
        fprintf(f, "\n");
        fclose(f);
    }
    va_end(args);
}

QImage qImageFromLibRawProcessedThumb(const libraw_processed_image_t *thumb)
{
    if (!thumb || !thumb->data || thumb->width <= 0 || thumb->height <= 0) {
        return QImage();
    }

    if (thumb->type == LIBRAW_IMAGE_JPEG) {
        return QImage::fromData(reinterpret_cast<const uchar *>(thumb->data),
                                thumb->data_size,
                                "JPEG");
    }

    if (thumb->type != LIBRAW_IMAGE_BITMAP) {
        return QImage();
    }

    const int width = static_cast<int>(thumb->width);
    const int height = static_cast<int>(thumb->height);
    const int colors = static_cast<int>(thumb->colors);
    const int bits = static_cast<int>(thumb->bits);
    if (colors <= 0 || (bits != 8 && bits != 16)) {
        return QImage();
    }

    QImage image(width, height, QImage::Format_RGB32);
    if (image.isNull()) {
        return QImage();
    }

    const uchar *src8 = reinterpret_cast<const uchar *>(thumb->data);
    const ushort *src16 = reinterpret_cast<const ushort *>(thumb->data);
    const int samplesPerPixel = colors;
    for (int y = 0; y < height; ++y) {
        QRgb *dst = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < width; ++x) {
            const int idx = (y * width + x) * samplesPerPixel;
            int r = 0;
            int g = 0;
            int b = 0;
            if (bits == 8) {
                if (colors >= 3) {
                    r = src8[idx + 0];
                    g = src8[idx + 1];
                    b = src8[idx + 2];
                } else {
                    r = g = b = src8[idx];
                }
            } else {
                if (colors >= 3) {
                    r = src16[idx + 0] >> 8;
                    g = src16[idx + 1] >> 8;
                    b = src16[idx + 2] >> 8;
                } else {
                    r = g = b = src16[idx] >> 8;
                }
            }
            dst[x] = qRgb(r, g, b);
        }
    }
    return image;
}

// Direct JPEG thumbnail extraction from RAF files
// RAF files contain an embedded JPEG thumbnail that can be extracted directly
// without relying on external tools like exiftool
QImage extractEmbeddedJpegFromRaf(const QString &inputPath, QString *error = nullptr)
{
    QFile file(inputPath);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Cannot open file for direct thumbnail extraction");
        return QImage();
    }

    const QByteArray data = file.readAll();
    file.close();

    if (data.size() < 12) {
        if (error) *error = QStringLiteral("File too small for RAF format");
        return QImage();
    }

    // Search for JPEG SOI marker (0xFF 0xD8) in the file
    // RAF files typically have the JPEG thumbnail embedded somewhere in the file
    const uchar *buf = reinterpret_cast<const uchar *>(data.constData());
    const size_t size = static_cast<size_t>(data.size());

    // Search for JPEG start marker
    const int soiMarker[2] = {0xFF, 0xD8};
    size_t jpegStart = 0;
    for (size_t i = 0; i < size - 1; ++i) {
        if (buf[i] == soiMarker[0] && buf[i + 1] == soiMarker[1]) {
            jpegStart = i;
            break;
        }
    }

    if (jpegStart == 0) {
        if (error) *error = QStringLiteral("No JPEG thumbnail found in RAF file");
        return QImage();
    }

    // Search for JPEG EOI marker (0xFF 0xD9)
    const int eoiMarker[2] = {0xFF, 0xD9};
    size_t jpegEnd = 0;
    for (size_t i = size - 2; i > jpegStart; --i) {
        if (buf[i] == eoiMarker[0] && buf[i + 1] == eoiMarker[1]) {
            jpegEnd = i + 2;
            break;
        }
    }

    if (jpegEnd <= jpegStart) {
        if (error) *error = QStringLiteral("JPEG thumbnail found but EOI marker missing");
        return QImage();
    }

    // Extract the JPEG data
    const QByteArray jpegData = data.mid(static_cast<int>(jpegStart), static_cast<int>(jpegEnd - jpegStart));
    if (jpegData.size() < 4) {
        if (error) *error = QStringLiteral("Extracted JPEG data too small");
        return QImage();
    }

    QImage img = QImage::fromData(reinterpret_cast<const uchar *>(jpegData.constData()),
                                  jpegData.size(), "JPEG");
    if (img.isNull()) {
        if (error) *error = QStringLiteral("Failed to decode extracted JPEG thumbnail");
        return QImage();
    }

    return img;
}

QImage extractThumbnailWithExifTool(const QString &inputPath, QString *error = nullptr)
{
    QString exifTool = QStandardPaths::findExecutable(QStringLiteral("exiftool"));
    if (exifTool.isEmpty()) {
        const QString hb1 = QStringLiteral("/opt/homebrew/bin/exiftool");
        const QString hb2 = QStringLiteral("/usr/local/bin/exiftool");
        if (QFile::exists(hb1)) {
            exifTool = hb1;
        } else if (QFile::exists(hb2)) {
            exifTool = hb2;
        } else {
            logProcessing("extractThumbnailWithExifTool: exiftool not found for %s", inputPath.toUtf8().constData());
            if (error) *error = QStringLiteral("exiftool not found");
            return QImage();
        }
    }
    const QStringList tags = {
        QStringLiteral("-b"),
        QStringLiteral("-PreviewImage"),
        inputPath
    };

    QProcess process;
    process.start(exifTool, tags);
    if (!process.waitForFinished(15000) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        const int exitCode = process.exitCode();
        const QByteArray stdoutOut = process.readAllStandardOutput();
        const QByteArray stderrOut = process.readAllStandardError();
        QProcess thumbProcess;
        thumbProcess.start(exifTool, {QStringLiteral("-b"), QStringLiteral("-ThumbnailImage"), inputPath});
        if (!thumbProcess.waitForFinished(15000) || thumbProcess.exitStatus() != QProcess::NormalExit || thumbProcess.exitCode() != 0) {
            const int thumbExit = thumbProcess.exitCode();
            const QByteArray thumbOut = thumbProcess.readAllStandardOutput();
            const QByteArray thumbErr = thumbProcess.readAllStandardError();
            logProcessing("extractThumbnailWithExifTool: exiftool '%s' failed (code=%d, stdout=%zu, stderr_snippet='%s'); fallback failed (code=%d, stdout=%zu, stderr_snippet='%s') for %s",
                          exifTool.toUtf8().constData(),
                          exitCode,
                          static_cast<size_t>(stdoutOut.size()),
                          QString::fromUtf8(stderrOut).left(200).toUtf8().constData(),
                          thumbExit,
                          static_cast<size_t>(thumbOut.size()),
                          QString::fromUtf8(thumbErr).left(200).toUtf8().constData(),
                          inputPath.toUtf8().constData());
            if (error) {
                *error = QStringLiteral("exiftool failed (code=%1); fallback failed (code=%2)").arg(exitCode).arg(thumbExit);
            }
            return QImage();
        }
        const QByteArray out = thumbProcess.readAllStandardOutput();
        QImage img = QImage::fromData(out);
        if (img.isNull()) {
            logProcessing("extractThumbnailWithExifTool: exiftool fallback produced data but QImage::fromData failed (bytes=%zu) for %s",
                          static_cast<size_t>(out.size()), inputPath.toUtf8().constData());
            if (error) *error = QStringLiteral("exiftool returned data but QImage::fromData failed (fallback)");
        }
        return img;
    }

    const QByteArray out = process.readAllStandardOutput();
    QImage img = QImage::fromData(out);
    if (img.isNull()) {
        logProcessing("extractThumbnailWithExifTool: exiftool produced data but QImage::fromData failed (bytes=%zu) for %s",
                      static_cast<size_t>(out.size()), inputPath.toUtf8().constData());
        if (error) *error = QStringLiteral("exiftool returned data but QImage::fromData failed");
    }
    return img;
}

QString findExifToolExecutable()
{
    QString exifTool = QStandardPaths::findExecutable(QStringLiteral("exiftool"));
    if (exifTool.isEmpty()) {
        const QString hb1 = QStringLiteral("/opt/homebrew/bin/exiftool");
        const QString hb2 = QStringLiteral("/usr/local/bin/exiftool");
        if (QFile::exists(hb1)) {
            exifTool = hb1;
        } else if (QFile::exists(hb2)) {
            exifTool = hb2;
        }
    }
    return exifTool;
}

bool saveDebugPGM(const QString &path, const std::vector<uint16_t> &data, int w, int h)
{
    FILE *f = fopen(path.toUtf8().constData(), "wb");
    if (!f) return false;
    // PGM P5 header: magic, width, height, max value (65535 for 16-bit)
    fprintf(f, "P5\n%d %d\n65535\n", w, h);
    // PGM 16-bit data must be big-endian
    for (uint16_t val : data) {
        unsigned char bytes[2];
        bytes[0] = static_cast<unsigned char>((val >> 8) & 0xFF);
        bytes[1] = static_cast<unsigned char>(val & 0xFF);
        fwrite(bytes, 1, 2, f);
    }
    fclose(f);
    return true;
}

uint16_t planeSampleClamped(const std::vector<uint16_t> &plane,
                            int planeWidth,
                            int planeHeight,
                            int x,
                            int y)
{
    if (planeWidth <= 0 || planeHeight <= 0) {
        return 0;
    }

    if (x < 0) {
        x = 0;
    } else if (x >= planeWidth) {
        x = planeWidth - 1;
    }

    if (y < 0) {
        y = 0;
    } else if (y >= planeHeight) {
        y = planeHeight - 1;
    }

    return plane[static_cast<size_t>(y) * static_cast<size_t>(planeWidth) +
                 static_cast<size_t>(x)];
}

uint16_t averageSamples(const std::vector<uint16_t> &plane,
                        const std::vector<uint8_t> &mask,
                        int planeWidth,
                        int planeHeight,
                        const int offsets[][2],
                        int offsetCount,
                        int x,
                        int y)
{
    uint32_t sum = 0;
    int count = 0;
    for (int i = 0; i < offsetCount; ++i) {
        const int nx = x + offsets[i][0];
        const int ny = y + offsets[i][1];
        if (nx < 0 || nx >= planeWidth || ny < 0 || ny >= planeHeight) {
            continue;
        }
        const size_t idx = static_cast<size_t>(ny) * static_cast<size_t>(planeWidth) +
                           static_cast<size_t>(nx);
        if (!mask[idx]) {
            continue;
        }
        sum += plane[idx];
        count++;
    }

    if (count == 0) {
        return 0;
    }
    return static_cast<uint16_t>((sum + static_cast<uint32_t>(count / 2)) / static_cast<uint32_t>(count));
}

void fillSparsePlane(std::vector<uint16_t> &plane,
                     const std::vector<uint8_t> &mask,
                     int planeWidth,
                     int planeHeight);

void expandDiagonalPlane(const std::vector<uint16_t> &sourcePlane,
                         const std::vector<uint8_t> &sourceMask,
                         int sourceWidth,
                         int sourceHeight,
                         int phaseBase,
                         std::vector<uint16_t> &expandedPlane,
                         int expandedWidth)
{
    expandedPlane.assign(static_cast<size_t>(expandedWidth) * static_cast<size_t>(sourceHeight), 0);
    std::vector<uint8_t> mask(static_cast<size_t>(expandedWidth) * static_cast<size_t>(sourceHeight), 0);

    for (int y = 0; y < sourceHeight; ++y) {
        const int phase = ((y & 1) == 0) ? phaseBase : (1 - phaseBase);
        for (int x = 0; x < sourceWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(sourceWidth) +
                                  static_cast<size_t>(x);
            if (!sourceMask.empty() && !sourceMask[srcIdx]) {
                continue;
            }
            const int outX = x * 2 + phase;
            const size_t dstIdx = static_cast<size_t>(y) * static_cast<size_t>(expandedWidth) +
                                  static_cast<size_t>(outX);
            expandedPlane[dstIdx] = sourcePlane[srcIdx];
            mask[dstIdx] = 1;
        }
    }

    const int diagonalOffsets[4][2] = {
        {-1, -1}, {1, -1}, {-1, 1}, {1, 1}
    };
    const int horizontalOffsets[2][2] = {
        {-1, 0}, {1, 0}
    };
    const int verticalOffsets[2][2] = {
        {0, -1}, {0, 1}
    };

    for (int y = 0; y < sourceHeight; ++y) {
        for (int x = 0; x < expandedWidth; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(expandedWidth) +
                               static_cast<size_t>(x);
            if (mask[idx]) {
                continue;
            }

            uint16_t value = averageSamples(expandedPlane, mask, expandedWidth, sourceHeight,
                                            horizontalOffsets, 2, x, y);
            if (value == 0) {
                value = averageSamples(expandedPlane, mask, expandedWidth, sourceHeight,
                                       diagonalOffsets, 4, x, y);
            }
            if (value == 0) {
                value = averageSamples(expandedPlane, mask, expandedWidth, sourceHeight,
                                       verticalOffsets, 2, x, y);
            }
            expandedPlane[idx] = value;
        }
    }
}

template <typename T>
double sampleCompactPhasePlane(const std::vector<T> &plane,
                               int compactWidth,
                               int planeHeight,
                               int phaseBase,
                               double sx,
                               double sy)
{
    if (compactWidth <= 0 || planeHeight <= 0 || plane.empty()) {
        return 0.0;
    }

    sy = std::clamp(sy, 0.0, static_cast<double>(planeHeight - 1));
    const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, planeHeight - 1);
    const int y1 = std::clamp(y0 + 1, 0, planeHeight - 1);
    const double fy = sy - static_cast<double>(y0);

    auto sampleRow = [&](int row) -> double {
        const int phase = ((row & 1) == 0) ? phaseBase : (1 - phaseBase);
        double u = (sx - static_cast<double>(phase)) * 0.5;
        u = std::clamp(u, 0.0, static_cast<double>(compactWidth - 1));
        const int x0 = std::clamp(static_cast<int>(std::floor(u)), 0, compactWidth - 1);
        const int x1 = std::clamp(x0 + 1, 0, compactWidth - 1);
        const double fx = u - static_cast<double>(x0);
        const double v0 = static_cast<double>(plane[static_cast<size_t>(row) * static_cast<size_t>(compactWidth) +
                                                     static_cast<size_t>(x0)]);
        const double v1 = static_cast<double>(plane[static_cast<size_t>(row) * static_cast<size_t>(compactWidth) +
                                                     static_cast<size_t>(x1)]);
        return (1.0 - fx) * v0 + fx * v1;
    };

    const double row0 = sampleRow(y0);
    const double row1 = sampleRow(y1);
    return (1.0 - fy) * row0 + fy * row1;
}

template <typename T>
double sampleCompactPhasePlaneDirectional(const std::vector<T> &plane,
                                          int compactWidth,
                                          int planeHeight,
                                          int phaseBase,
                                          double sx,
                                          double sy,
                                          bool preferHorizontal)
{
    if (compactWidth <= 0 || planeHeight <= 0 || plane.empty()) {
        return 0.0;
    }

    sy = std::clamp(sy, 0.0, static_cast<double>(planeHeight - 1));
    const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, planeHeight - 1);
    const int y1 = std::clamp(y0 + 1, 0, planeHeight - 1);
    const double fy = sy - static_cast<double>(y0);

    auto sampleHorizontal = [&](int row) -> double {
        const int phase = ((row & 1) == 0) ? phaseBase : (1 - phaseBase);
        double u = (sx - static_cast<double>(phase)) * 0.5;
        u = std::clamp(u, 0.0, static_cast<double>(compactWidth - 1));
        const int x0 = std::clamp(static_cast<int>(std::floor(u)), 0, compactWidth - 1);
        const int x1 = std::clamp(x0 + 1, 0, compactWidth - 1);
        const double fx = u - static_cast<double>(x0);
        const double v0 = static_cast<double>(plane[static_cast<size_t>(row) * static_cast<size_t>(compactWidth) +
                                                     static_cast<size_t>(x0)]);
        const double v1 = static_cast<double>(plane[static_cast<size_t>(row) * static_cast<size_t>(compactWidth) +
                                                     static_cast<size_t>(x1)]);
        return (1.0 - fx) * v0 + fx * v1;
    };

    if (preferHorizontal || y0 == y1) {
        const double row0 = sampleHorizontal(y0);
        const double row1 = sampleHorizontal(y1);
        return (1.0 - fy) * row0 + fy * row1;
    }

    const int phase0 = ((y0 & 1) == 0) ? phaseBase : (1 - phaseBase);
    const int phase1 = ((y1 & 1) == 0) ? phaseBase : (1 - phaseBase);
    int x0 = static_cast<int>(std::floor((sx - static_cast<double>(phase0)) * 0.5 + 0.5));
    int x1 = static_cast<int>(std::floor((sx - static_cast<double>(phase1)) * 0.5 + 0.5));
    x0 = std::clamp(x0, 0, compactWidth - 1);
    x1 = std::clamp(x1, 0, compactWidth - 1);
    const double v0 = static_cast<double>(plane[static_cast<size_t>(y0) * static_cast<size_t>(compactWidth) +
                                                 static_cast<size_t>(x0)]);
    const double v1 = static_cast<double>(plane[static_cast<size_t>(y1) * static_cast<size_t>(compactWidth) +
                                                 static_cast<size_t>(x1)]);
    return (1.0 - fy) * v0 + fy * v1;
}

std::vector<OffsetScore> deriveSameColorOffsets(const std::vector<uint16_t> &primary,
                                                const std::vector<uint8_t> &primaryChannels,
                                                const std::vector<uint16_t> &secondary,
                                                const std::vector<uint8_t> &secondaryChannels,
                                                int width,
                                                int height,
                                                uint8_t channel,
                                                int parityClass,
                                                int radius,
                                                int topCount)
{
    std::vector<OffsetScore> scores;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            if (dx == 0 && dy == 0) {
                continue;
            }

            long double sumPrimary = 0.0;
            long double sumSecondary = 0.0;
            long double sumPrimary2 = 0.0;
            long double sumSecondary2 = 0.0;
            long double sumProduct = 0.0;
            uint64_t count = 0;
            for (int y = 0; y < height; ++y) {
                const int ny = y + dy;
                if (ny < 0 || ny >= height) {
                    continue;
                }
                for (int x = 0; x < width; ++x) {
                    const int nx = x + dx;
                    if (nx < 0 || nx >= width) {
                        continue;
                    }
                    const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                    const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(width) + static_cast<size_t>(nx);
                    if (primary[idx] == 0 || secondary[nidx] == 0) {
                        continue;
                    }
                    const int thisParity = ((y & 1) << 1) | (x & 1);
                    if (thisParity != parityClass) {
                        continue;
                    }
                    if (primaryChannels[idx] != channel || secondaryChannels[nidx] != channel) {
                        continue;
                    }
                    const uint16_t primarySample = primary[idx];
                    const uint16_t secondarySample = secondary[nidx];
                    sumPrimary += primarySample;
                    sumSecondary += secondarySample;
                    sumPrimary2 += static_cast<long double>(primarySample) * static_cast<long double>(primarySample);
                    sumSecondary2 += static_cast<long double>(secondarySample) * static_cast<long double>(secondarySample);
                    sumProduct += static_cast<long double>(primarySample) * static_cast<long double>(secondarySample);
                    count++;
                }
            }

            if (count > 0) {
                OffsetScore score;
                score.dx = dx;
                score.dy = dy;
                score.count = count;
                if (sumSecondary > 0.0) {
                    score.gain = static_cast<double>(sumPrimary / sumSecondary);
                }

                const long double countLd = static_cast<long double>(count);
                const long double meanPrimary = sumPrimary / countLd;
                const long double meanSecondary = sumSecondary / countLd;
                const long double cov = (sumProduct / countLd) - (meanPrimary * meanSecondary);
                const long double varPrimary = (sumPrimary2 / countLd) - (meanPrimary * meanPrimary);
                const long double varSecondary = (sumSecondary2 / countLd) - (meanSecondary * meanSecondary);
                if (varPrimary > 0.0 && varSecondary > 0.0) {
                    score.corr = static_cast<double>(cov / std::sqrt(varPrimary * varSecondary));
                }

                long double relErrSum = 0.0;
                for (int y = 0; y < height; ++y) {
                    const int ny = y + dy;
                    if (ny < 0 || ny >= height) {
                        continue;
                    }
                    for (int x = 0; x < width; ++x) {
                        const int nx = x + dx;
                        if (nx < 0 || nx >= width) {
                            continue;
                        }
                        const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                        const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(width) + static_cast<size_t>(nx);
                        if (primary[idx] == 0 || secondary[nidx] == 0) {
                            continue;
                        }
                        const int thisParity = ((y & 1) << 1) | (x & 1);
                        if (thisParity != parityClass) {
                            continue;
                        }
                        if (primaryChannels[idx] != channel || secondaryChannels[nidx] != channel) {
                            continue;
                        }

                        const long double primarySample = primary[idx];
                        const long double mappedSecondary = static_cast<long double>(secondary[nidx]) * score.gain;
                        const long double denom = primarySample > 1.0 ? primarySample : 1.0;
                        relErrSum += std::abs(primarySample - mappedSecondary) / denom;
                    }
                }
                score.meanRelativeError = static_cast<double>(relErrSum / countLd);
                scores.push_back(score);
            }
        }
    }

    std::sort(scores.begin(), scores.end(), [](const OffsetScore &a, const OffsetScore &b) {
        if (std::abs(a.corr - b.corr) > 1e-9) {
            return a.corr > b.corr;
        }
        if (std::abs(a.meanRelativeError - b.meanRelativeError) > 1e-9) {
            return a.meanRelativeError < b.meanRelativeError;
        }
        if (a.count != b.count) {
            return a.count > b.count;
        }
        const int da = a.dx * a.dx + a.dy * a.dy;
        const int db = b.dx * b.dx + b.dy * b.dy;
        return da < db;
    });

    if (static_cast<int>(scores.size()) > topCount) {
        scores.resize(static_cast<size_t>(topCount));
    }
    return scores;
}

// Scales the merged linear CFA so that outputRange lands on 65535.
void quantizeMerged(const std::vector<float> &merged,
                    double outputRange,
                    std::vector<uint16_t> &codes)
{
    codes.resize(merged.size());
    const float scale = static_cast<float>(65535.0 / outputRange);
    superccd::parallel::forRanges(0, merged.size(), 131072, [&](size_t begin, size_t end, unsigned) {
        for (size_t i = begin; i < end; ++i) {
            codes[i] = static_cast<uint16_t>(std::min(merged[i] * scale + 0.5f, 65535.0f));
        }
    });
}

// Suppresses the false color the diagonal lattice produces at fine detail.
//
// Chroma is filtered as log ratios to green. In that form a bright edge carries
// the same chroma weight as a dark one, so color cannot bleed from highlights into
// shadows the way it does with absolute differences. Luminance is restored
// afterwards, so sharpness is unaffected. The data must be white balanced.
void suppressFalseColor(std::vector<float> &rgb, int width, int height)
{
    if (width < 8 || height < 8) {
        return;
    }
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    constexpr float kFloor = 1.0f / 8192.0f;

    std::vector<float> logGreen(pixelCount);
    std::vector<float> chromaRed(pixelCount);
    std::vector<float> chromaBlue(pixelCount);
    superccd::parallel::forRows(height, 8, [&](int y, unsigned) {
        for (int x = 0; x < width; ++x) {
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            const float green = std::log2(std::max(rgb[index * 3 + 1], kFloor));
            logGreen[index] = green;
            chromaRed[index] = std::log2(std::max(rgb[index * 3 + 0], kFloor)) - green;
            chromaBlue[index] = std::log2(std::max(rgb[index * 3 + 2], kFloor)) - green;
        }
    });

    // A diamond window: it reaches both halves of the lattice, and its shape
    // matches the frequencies a 45-degree sensor can actually record.
    struct ChromaTap {
        int dx;
        int dy;
        std::ptrdiff_t offset;
        float weight;
    };
    constexpr int kRadius = 3;
    std::vector<ChromaTap> taps;
    for (int dy = -kRadius; dy <= kRadius; ++dy) {
        for (int dx = -kRadius; dx <= kRadius; ++dx) {
            const int distance = std::abs(dx) + std::abs(dy);
            if (distance <= kRadius) {
                taps.push_back({dx, dy,
                                static_cast<std::ptrdiff_t>(dy) * width + dx,
                                static_cast<float>(kRadius + 1 - distance)});
            }
        }
    }

    superccd::parallel::forRows(height, 8, [&](int y, unsigned) {
        for (int x = 0; x < width; ++x) {
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            const float center = logGreen[index];

            // Dark pixels have noisy logs, so the edge test has to loosen there
            // or the noise would exclude every neighbor.
            const float level = rgb[index * 3 + 1];
            const float edgeLimit = std::min(0.08f + 0.002f / std::max(level, kFloor), 2.0f);

            float sumRed = 0.0f;
            float sumBlue = 0.0f;
            float sumWeight = 0.0f;
            const bool interior = x >= kRadius && x < width - kRadius &&
                                  y >= kRadius && y < height - kRadius;
            for (const ChromaTap &tap : taps) {
                const size_t neighbor = interior
                    ? static_cast<size_t>(static_cast<std::ptrdiff_t>(index) + tap.offset)
                    : static_cast<size_t>(std::clamp(y + tap.dy, 0, height - 1)) *
                          static_cast<size_t>(width) +
                      static_cast<size_t>(std::clamp(x + tap.dx, 0, width - 1));
                if (std::abs(logGreen[neighbor] - center) > edgeLimit) {
                    continue;
                }
                sumRed += chromaRed[neighbor] * tap.weight;
                sumBlue += chromaBlue[neighbor] * tap.weight;
                sumWeight += tap.weight;
            }
            if (sumWeight <= 0.0f) {
                continue;
            }

            const float filteredRed = sumRed / sumWeight;
            const float filteredBlue = sumBlue / sumWeight;
            const float deviation = std::max(std::abs(chromaRed[index] - filteredRed),
                                             std::abs(chromaBlue[index] - filteredBlue));
            const float strength = 0.55f + 0.40f * std::min(deviation / 0.05f, 1.0f);
            const float mixedRed = chromaRed[index] + (filteredRed - chromaRed[index]) * strength;
            const float mixedBlue = chromaBlue[index] + (filteredBlue - chromaBlue[index]) * strength;

            float *pixel = rgb.data() + index * 3;
            const float before = pixel[0] + 2.0f * pixel[1] + pixel[2];
            const float green = std::exp2(center);
            const float red = green * std::exp2(mixedRed);
            const float blue = green * std::exp2(mixedBlue);
            const float after = red + 2.0f * green + blue;
            if (after > 0.0f && before > 0.0f) {
                const float scale = before / after;
                pixel[0] = red * scale;
                pixel[1] = green * scale;
                pixel[2] = blue * scale;
            }
        }
    });
}

// Demosaics the merged CFA and rectifies the 45-degree lattice to the 12 MP grid.
// The interpolation runs on white-balanced data, where the color-difference
// steps work best. Values above 1.0 are the R highlights and pass through
// untouched.
bool demosaicToRectified(const std::vector<float> &cfa,
                         int width,
                         int height,
                         const SuperCCDMetadata &metadata,
                         double nominalWhite,
                         const std::array<double, 3> &whiteBalance,
                         std::vector<float> &rectifiedRgb,
                         int &rectWidthOut,
                         int &rectHeightOut,
                         QString &error)
{
    const size_t sourcePixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (width < 2 || height < 2 || cfa.size() < sourcePixelCount) {
        error = QStringLiteral("Invalid merged CFA data.");
        return false;
    }

    enum class CfaColor { Red, Green, Blue };
    auto colorAt = [](int x, int y) -> CfaColor {
        if ((y & 1) == 0) {
            return (x & 1) == 0 ? CfaColor::Green : CfaColor::Blue;
        }
        return (x & 1) == 0 ? CfaColor::Red : CfaColor::Green;
    };
    const float blackScale = static_cast<float>(1.0 / std::max(nominalWhite, 1.0));
    const float greenBlack = metadata.hasBlackLevels
        ? static_cast<float>((metadata.blackLevels[0] + metadata.blackLevels[3]) * 0.5) * blackScale
        : 0.0f;
    const float blueBlack = metadata.hasBlackLevels
        ? static_cast<float>(metadata.blackLevels[1]) * blackScale
        : 0.0f;
    const float redBlack = metadata.hasBlackLevels
        ? static_cast<float>(metadata.blackLevels[2]) * blackScale
        : 0.0f;
    const float redGain = static_cast<float>(whiteBalance[0]);
    const float greenGain = static_cast<float>(whiteBalance[1]);
    const float blueGain = static_cast<float>(whiteBalance[2]);

    // Black level and white balance are applied once up front, because the
    // interpolation below reads every sample many times.
    std::vector<float> balanced(sourcePixelCount);
    superccd::parallel::forRows(height, 16, [&](int y, unsigned) {
        const size_t rowOffset = static_cast<size_t>(y) * static_cast<size_t>(width);
        const float evenBlack = (y & 1) == 0 ? greenBlack : redBlack;
        const float evenGain = (y & 1) == 0 ? greenGain : redGain;
        const float oddBlack = (y & 1) == 0 ? blueBlack : greenBlack;
        const float oddGain = (y & 1) == 0 ? blueGain : greenGain;
        for (int x = 0; x < width; ++x) {
            const size_t index = rowOffset + static_cast<size_t>(x);
            balanced[index] = (x & 1) == 0
                ? std::max(0.0f, cfa[index] - evenBlack) * evenGain
                : std::max(0.0f, cfa[index] - oddBlack) * oddGain;
        }
    });

    auto sample = [&](int x, int y) -> float {
        x = std::clamp(x, 0, width - 1);
        y = std::clamp(y, 0, height - 1);
        return balanced[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
    };

    const int fujiWidth = metadata.fujiWidth > 0 ? metadata.fujiWidth : width / 2;
    const int rectWidth = fujiWidth * 2 + 1;
    const int rectHeight = (height - fujiWidth) * 2 + 1;
    if (rectWidth <= 0 || rectHeight <= 0) {
        error = QStringLiteral("Invalid Fuji sensor geometry.");
        return false;
    }

    // Green carries most edge detail. Reconstruct it first along the smoother
    // direction so red/blue can be interpolated as color differences instead
    // of as unrelated intensity planes.
    std::vector<float> green(sourcePixelCount, 0.0f);
    superccd::parallel::forRows(height, 8, [&](int y, unsigned) {
        // Only the sensor diamond holds data, which is half of the canvas. The
        // margin covers the neighbors read by the red and blue interpolation.
        constexpr int kMargin = 3;
        const int first = std::max(std::abs(fujiWidth - y) - kMargin, 0);
        const int last = std::min({width,
                                   rectHeight + fujiWidth - y + kMargin,
                                   rectWidth - fujiWidth + y + kMargin});
        for (int x = first; x < last; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            const float center = sample(x, y);
            if (colorAt(x, y) == CfaColor::Green) {
                green[idx] = center;
                continue;
            }

            bool haveHorizontal = x > 0 && x + 1 < width;
            bool haveVertical = y > 0 && y + 1 < height;
            float horizontal = 0.0f;
            float vertical = 0.0f;
            float gradientHorizontal = 0.0f;
            float gradientVertical = 0.0f;

            if (haveHorizontal) {
                const float left = sample(x - 1, y);
                const float right = sample(x + 1, y);
                horizontal = (left + right) * 0.5f;
                gradientHorizontal = std::abs(left - right);
                if (x > 1 && x + 2 < width) {
                    const float left2 = sample(x - 2, y);
                    const float right2 = sample(x + 2, y);
                    horizontal += (2.0f * center - left2 - right2) * 0.25f;
                    horizontal = std::clamp(horizontal, std::min(left, right), std::max(left, right));
                    gradientHorizontal += std::abs(2.0f * center - left2 - right2);
                }
            }
            if (haveVertical) {
                const float up = sample(x, y - 1);
                const float down = sample(x, y + 1);
                vertical = (up + down) * 0.5f;
                gradientVertical = std::abs(up - down);
                if (y > 1 && y + 2 < height) {
                    const float up2 = sample(x, y - 2);
                    const float down2 = sample(x, y + 2);
                    vertical += (2.0f * center - up2 - down2) * 0.25f;
                    vertical = std::clamp(vertical, std::min(up, down), std::max(up, down));
                    gradientVertical += std::abs(2.0f * center - up2 - down2);
                }
            }

            if (haveHorizontal && haveVertical) {
                if (gradientHorizontal < gradientVertical) {
                    green[idx] = horizontal;
                } else if (gradientVertical < gradientHorizontal) {
                    green[idx] = vertical;
                } else {
                    green[idx] = (horizontal + vertical) * 0.5f;
                }
            } else if (haveHorizontal) {
                green[idx] = horizontal;
            } else if (haveVertical) {
                green[idx] = vertical;
            } else {
                float sum = 0.0f;
                int count = 0;
                if (x > 0) {
                    sum += sample(x - 1, y);
                    ++count;
                }
                if (x + 1 < width) {
                    sum += sample(x + 1, y);
                    ++count;
                }
                if (y > 0) {
                    sum += sample(x, y - 1);
                    ++count;
                }
                if (y + 1 < height) {
                    sum += sample(x, y + 1);
                    ++count;
                }
                green[idx] = count > 0 ? sum / static_cast<float>(count) : center;
            }
        }
    });

    const size_t rectPixelCount = static_cast<size_t>(rectWidth) * static_cast<size_t>(rectHeight);
    std::vector<uint8_t> rectifiedMask;
    try {
        rectifiedRgb.assign(rectPixelCount * 3, 0.0f);
        rectifiedMask.assign(rectPixelCount, 0);
    } catch (const std::bad_alloc &) {
        error = QStringLiteral("Failed to allocate rectified image.");
        return false;
    }

    auto greenAt = [&](int x, int y) -> float {
        x = std::clamp(x, 0, width - 1);
        y = std::clamp(y, 0, height - 1);
        return green[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
    };
    auto axisColorDifference = [&](int x, int y, int dx, int dy) -> float {
        float sum = 0.0f;
        int count = 0;
        const int x0 = x - dx;
        const int y0 = y - dy;
        if (x0 >= 0 && x0 < width && y0 >= 0 && y0 < height) {
            sum += sample(x0, y0) - greenAt(x0, y0);
            ++count;
        }
        const int x1 = x + dx;
        const int y1 = y + dy;
        if (x1 >= 0 && x1 < width && y1 >= 0 && y1 < height) {
            sum += sample(x1, y1) - greenAt(x1, y1);
            ++count;
        }
        return count > 0 ? sum / static_cast<float>(count) : 0.0f;
    };
    auto diagonalColorDifference = [&](int x, int y) -> float {
        const bool haveBackslash = x > 0 && x + 1 < width && y > 0 && y + 1 < height;
        const bool haveSlash = x > 0 && x + 1 < width && y > 0 && y + 1 < height;
        if (haveBackslash && haveSlash) {
            const float nw = sample(x - 1, y - 1);
            const float se = sample(x + 1, y + 1);
            const float ne = sample(x + 1, y - 1);
            const float sw = sample(x - 1, y + 1);
            const float backslash = ((nw - greenAt(x - 1, y - 1)) +
                                     (se - greenAt(x + 1, y + 1))) * 0.5f;
            const float slash = ((ne - greenAt(x + 1, y - 1)) +
                                 (sw - greenAt(x - 1, y + 1))) * 0.5f;
            const float gradientBackslash = std::abs(nw - se) +
                                            std::abs(greenAt(x - 1, y - 1) - greenAt(x + 1, y + 1));
            const float gradientSlash = std::abs(ne - sw) +
                                        std::abs(greenAt(x + 1, y - 1) - greenAt(x - 1, y + 1));
            if (gradientBackslash < gradientSlash) {
                return backslash;
            }
            if (gradientSlash < gradientBackslash) {
                return slash;
            }
            return (backslash + slash) * 0.5f;
        }

        float sum = 0.0f;
        int count = 0;
        for (int dy = -1; dy <= 1; dy += 2) {
            for (int dx = -1; dx <= 1; dx += 2) {
                const int nx = x + dx;
                const int ny = y + dy;
                if (nx < 0 || nx >= width || ny < 0 || ny >= height) {
                    continue;
                }
                sum += sample(nx, ny) - greenAt(nx, ny);
                ++count;
            }
        }
        return count > 0 ? sum / static_cast<float>(count) : 0.0f;
    };
    auto demosaicPixel = [&](int x, int y, float &r, float &g, float &b) {
        const float center = sample(x, y);
        g = greenAt(x, y);
        switch (colorAt(x, y)) {
        case CfaColor::Red:
            r = center;
            b = g + diagonalColorDifference(x, y);
            break;
        case CfaColor::Blue:
            b = center;
            r = g + diagonalColorDifference(x, y);
            break;
        case CfaColor::Green:
            if ((y & 1) == 0) {
                b = g + axisColorDifference(x, y, 1, 0);
                r = g + axisColorDifference(x, y, 0, 1);
            } else {
                r = g + axisColorDifference(x, y, 1, 0);
                b = g + axisColorDifference(x, y, 0, 1);
            }
            break;
        }
        r = std::max(r, 0.0f);
        g = std::max(g, 0.0f);
        b = std::max(b, 0.0f);
    };

    superccd::parallel::forRows(height, 8, [&](int row, unsigned) {
        const int start = std::abs(fujiWidth - row);
        const int end = std::min({width, rectHeight + fujiWidth - row, rectWidth - fujiWidth + row});
        for (int col = start; col < end; ++col) {
            const int y = row + col - fujiWidth;
            const int x = fujiWidth - row + col;
            if (x >= 0 && x < rectWidth && y >= 0 && y < rectHeight) {
                const size_t rectIdx = static_cast<size_t>(y) * static_cast<size_t>(rectWidth) + static_cast<size_t>(x);
                float r = 0.0f;
                float g = 0.0f;
                float b = 0.0f;
                demosaicPixel(col, row, r, g, b);
                rectifiedRgb[rectIdx * 3 + 0] = r;
                rectifiedRgb[rectIdx * 3 + 1] = g;
                rectifiedRgb[rectIdx * 3 + 2] = b;
                rectifiedMask[rectIdx] = 1;
            }
        }
    });

    // The diagonal sensor mapping leaves a checkerboard of gaps. Fill those
    // before tone mapping, using the direction with the smallest green edge.
    constexpr float kGapGradientFloor = 1.0f / 65535.0f;
    superccd::parallel::forRows(rectHeight, 8, [&](int y, unsigned) {
        for (int x = 0; x < rectWidth; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(rectWidth) + static_cast<size_t>(x);
            if (rectifiedMask[idx]) {
                continue;
            }

            const bool haveLeft = x > 0 && rectifiedMask[idx - 1];
            const bool haveRight = x + 1 < rectWidth && rectifiedMask[idx + 1];
            const bool haveUp = y > 0 && rectifiedMask[idx - static_cast<size_t>(rectWidth)];
            const bool haveDown = y + 1 < rectHeight && rectifiedMask[idx + static_cast<size_t>(rectWidth)];
            const bool haveHorizontal = haveLeft && haveRight;
            const bool haveVertical = haveUp && haveDown;

            if (haveHorizontal || haveVertical) {
                for (int channel = 0; channel < 3; ++channel) {
                    float horizontal = 0.0f;
                    float vertical = 0.0f;
                    if (haveHorizontal) {
                        horizontal = (rectifiedRgb[(idx - 1) * 3 + static_cast<size_t>(channel)] +
                                      rectifiedRgb[(idx + 1) * 3 + static_cast<size_t>(channel)]) * 0.5f;
                    }
                    if (haveVertical) {
                        vertical = (rectifiedRgb[(idx - static_cast<size_t>(rectWidth)) * 3 + static_cast<size_t>(channel)] +
                                    rectifiedRgb[(idx + static_cast<size_t>(rectWidth)) * 3 + static_cast<size_t>(channel)]) * 0.5f;
                    }

                    if (haveHorizontal && haveVertical) {
                        const float gradientHorizontal =
                            std::abs(rectifiedRgb[(idx - 1) * 3 + 1] - rectifiedRgb[(idx + 1) * 3 + 1]);
                        const float gradientVertical =
                            std::abs(rectifiedRgb[(idx - static_cast<size_t>(rectWidth)) * 3 + 1] -
                                     rectifiedRgb[(idx + static_cast<size_t>(rectWidth)) * 3 + 1]);
                        const float horizontalWeight = 1.0f / (kGapGradientFloor + gradientHorizontal);
                        const float verticalWeight = 1.0f / (kGapGradientFloor + gradientVertical);
                        rectifiedRgb[idx * 3 + static_cast<size_t>(channel)] =
                            (horizontal * horizontalWeight + vertical * verticalWeight) /
                            (horizontalWeight + verticalWeight);
                    } else {
                        rectifiedRgb[idx * 3 + static_cast<size_t>(channel)] =
                            haveHorizontal ? horizontal : vertical;
                    }
                }
                continue;
            }

            float sums[3] = {0.0f, 0.0f, 0.0f};
            int count = 0;
            const size_t neighbors[4] = {
                haveLeft ? idx - 1 : idx,
                haveRight ? idx + 1 : idx,
                haveUp ? idx - static_cast<size_t>(rectWidth) : idx,
                haveDown ? idx + static_cast<size_t>(rectWidth) : idx
            };
            const bool present[4] = {haveLeft, haveRight, haveUp, haveDown};
            for (int neighbor = 0; neighbor < 4; ++neighbor) {
                if (!present[neighbor]) {
                    continue;
                }
                for (int channel = 0; channel < 3; ++channel) {
                    sums[channel] += rectifiedRgb[neighbors[neighbor] * 3 + static_cast<size_t>(channel)];
                }
                ++count;
            }
            if (count > 0) {
                for (int channel = 0; channel < 3; ++channel) {
                    rectifiedRgb[idx * 3 + static_cast<size_t>(channel)] =
                        sums[channel] / static_cast<float>(count);
                }
            }
        }
    });

    rectWidthOut = rectWidth;
    rectHeightOut = rectHeight;
    return true;
}

bool buildLinearRgbFromCfa(const std::vector<uint16_t> &cfa,
                           int width,
                           int height,
                           std::vector<uint16_t> &rgb,
                           int &rgbWidth,
                           int &rgbHeight,
                           QString &error)
{
    if (width < 2 || height < 2 || cfa.empty()) {
        error = QStringLiteral("Invalid CFA data for linear RGB conversion.");
        return false;
    }

    rgbWidth = width / 2;
    rgbHeight = height / 2;
    rgb.assign(static_cast<size_t>(rgbWidth) * static_cast<size_t>(rgbHeight) * 3, 0);

    double sumR = 0.0;
    double sumG = 0.0;
    double sumB = 0.0;
    uint32_t maxR = 1;
    uint32_t maxG = 1;
    uint32_t maxB = 1;

    for (int y = 0; y < rgbHeight; ++y) {
        const int srcY = y * 2;
        const size_t row0 = static_cast<size_t>(srcY) * static_cast<size_t>(width);
        const size_t row1 = static_cast<size_t>(srcY + 1) * static_cast<size_t>(width);
        for (int x = 0; x < rgbWidth; ++x) {
            const int srcX = x * 2;
            const uint16_t g1 = cfa[row0 + static_cast<size_t>(srcX)];
            const uint16_t b = cfa[row0 + static_cast<size_t>(srcX + 1)];
            const uint16_t r = cfa[row1 + static_cast<size_t>(srcX)];
            const uint16_t g2 = cfa[row1 + static_cast<size_t>(srcX + 1)];
            const uint32_t g = (static_cast<uint32_t>(g1) + static_cast<uint32_t>(g2)) / 2u;

            sumR += r;
            sumG += g;
            sumB += b;
            maxR = std::max(maxR, static_cast<uint32_t>(r));
            maxG = std::max(maxG, g);
            maxB = std::max(maxB, static_cast<uint32_t>(b));
        }
    }

    const double pixelCount = static_cast<double>(rgbWidth) * static_cast<double>(rgbHeight);
    const double avgR = sumR / pixelCount;
    const double avgG = sumG / pixelCount;
    const double avgB = sumB / pixelCount;
    const double gainR = avgR > 0.0 ? avgG / avgR : 1.0;
    const double gainB = avgB > 0.0 ? avgG / avgB : 1.0;

    for (int y = 0; y < rgbHeight; ++y) {
        const int srcY = y * 2;
        const size_t row0 = static_cast<size_t>(srcY) * static_cast<size_t>(width);
        const size_t row1 = static_cast<size_t>(srcY + 1) * static_cast<size_t>(width);
        for (int x = 0; x < rgbWidth; ++x) {
            const int srcX = x * 2;
            const uint16_t g1 = cfa[row0 + static_cast<size_t>(srcX)];
            const uint16_t b = cfa[row0 + static_cast<size_t>(srcX + 1)];
            const uint16_t r = cfa[row1 + static_cast<size_t>(srcX)];
            const uint16_t g2 = cfa[row1 + static_cast<size_t>(srcX + 1)];
            const double g = (static_cast<double>(g1) + static_cast<double>(g2)) * 0.5;

            const size_t dstIdx = (static_cast<size_t>(y) * static_cast<size_t>(rgbWidth) + static_cast<size_t>(x)) * 3;
            rgb[dstIdx + 0] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(r * gainR + 0.5), 0, 65535));
            rgb[dstIdx + 1] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(g + 0.5), 0, 65535));
            rgb[dstIdx + 2] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(b * gainB + 0.5), 0, 65535));
        }
    }

    return true;
}

double bilinearSamplePlane(const std::vector<uint16_t> &plane,
                           int width,
                           int height,
                           double x,
                           double y)
{
    if (plane.empty() || width <= 0 || height <= 0) {
        return 0.0;
    }

    x = std::clamp(x, 0.0, static_cast<double>(width - 1));
    y = std::clamp(y, 0.0, static_cast<double>(height - 1));

    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const double fx = x - static_cast<double>(x0);
    const double fy = y - static_cast<double>(y0);

    const double v00 = plane[static_cast<size_t>(y0) * static_cast<size_t>(width) + static_cast<size_t>(x0)];
    const double v10 = plane[static_cast<size_t>(y0) * static_cast<size_t>(width) + static_cast<size_t>(x1)];
    const double v01 = plane[static_cast<size_t>(y1) * static_cast<size_t>(width) + static_cast<size_t>(x0)];
    const double v11 = plane[static_cast<size_t>(y1) * static_cast<size_t>(width) + static_cast<size_t>(x1)];

    const double top = (1.0 - fx) * v00 + fx * v10;
    const double bottom = (1.0 - fx) * v01 + fx * v11;
    return (1.0 - fy) * top + fy * bottom;
}

double bilinearSamplePlaneD(const std::vector<double> &plane,
                            int width,
                            int height,
                            double x,
                            double y)
{
    if (plane.empty() || width <= 0 || height <= 0) {
        return 0.0;
    }

    x = std::clamp(x, 0.0, static_cast<double>(width - 1));
    y = std::clamp(y, 0.0, static_cast<double>(height - 1));

    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(x0 + 1, width - 1);
    const int y1 = std::min(y0 + 1, height - 1);
    const double fx = x - static_cast<double>(x0);
    const double fy = y - static_cast<double>(y0);

    const double v00 = plane[static_cast<size_t>(y0) * static_cast<size_t>(width) + static_cast<size_t>(x0)];
    const double v10 = plane[static_cast<size_t>(y0) * static_cast<size_t>(width) + static_cast<size_t>(x1)];
    const double v01 = plane[static_cast<size_t>(y1) * static_cast<size_t>(width) + static_cast<size_t>(x0)];
    const double v11 = plane[static_cast<size_t>(y1) * static_cast<size_t>(width) + static_cast<size_t>(x1)];

    const double top = (1.0 - fx) * v00 + fx * v10;
    const double bottom = (1.0 - fx) * v01 + fx * v11;
    return (1.0 - fy) * top + fy * bottom;
}

// Resamples the 45-degree demosaiced AMaZE image to an upright 6 MP scene.
// codeScale converts its 16-bit codes back to scene units.
bool rectifyDemosaicedRgb(const std::vector<uint16_t> &rgb,
                          int width,
                          int height,
                          const SuperCCDMetadata &metadata,
                          float codeScale,
                          superccd::SceneImage &scene,
                          QString &error)
{
    if (width <= 0 || height <= 0 ||
        rgb.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 3) {
        error = QStringLiteral("Invalid demosaiced RGB data.");
        return false;
    }

    const int fujiWidth = metadata.fujiWidth > 0 ? metadata.fujiWidth : width / 2;
    const int rectWidth = fujiWidth * 2 + 1;
    const int rectHeight = (height - fujiWidth) * 2 + 1;
    if (rectWidth <= 0 || rectHeight <= 0) {
        error = QStringLiteral("Invalid Fuji sensor geometry.");
        return false;
    }

    auto rowBounds = [&](int row) {
        const int start = std::abs(fujiWidth - row);
        const int end = std::min({width, rectHeight + fujiWidth - row, rectWidth - fujiWidth + row});
        return std::pair<int, int>(start, end);
    };

    constexpr double kInvSqrt2 = 0.7071067811865476;
    double minNativeX = std::numeric_limits<double>::max();
    double minNativeY = std::numeric_limits<double>::max();
    double maxNativeX = std::numeric_limits<double>::lowest();
    double maxNativeY = std::numeric_limits<double>::lowest();

    for (int row = 0; row < height; ++row) {
        const auto [start, end] = rowBounds(row);
        for (int col = start; col < end; ++col) {
            const double nativeX =
                static_cast<double>(fujiWidth - row + col) * kInvSqrt2;
            const double nativeY =
                static_cast<double>(row + col - fujiWidth) * kInvSqrt2;
            minNativeX = std::min(minNativeX, nativeX);
            minNativeY = std::min(minNativeY, nativeY);
            maxNativeX = std::max(maxNativeX, nativeX);
            maxNativeY = std::max(maxNativeY, nativeY);
        }
    }
    if (!(minNativeX <= maxNativeX) || !(minNativeY <= maxNativeY)) {
        error = QStringLiteral("Invalid Fuji sensor geometry.");
        return false;
    }

    const int nativeWidth =
        std::max(1, static_cast<int>(std::floor(maxNativeX - minNativeX + 1.5)));
    const int nativeHeight =
        std::max(1, static_cast<int>(std::floor(maxNativeY - minNativeY + 1.5)));
    const size_t nativePixelCount =
        static_cast<size_t>(nativeWidth) * static_cast<size_t>(nativeHeight);

    auto sampleRgb = [&](double srcX, double srcY, float out[3]) {
        if (srcX < 0.0 || srcX > static_cast<double>(width - 1) ||
            srcY < 0.0 || srcY > static_cast<double>(height - 1)) {
            out[0] = out[1] = out[2] = 0.0f;
            return;
        }

        const int x0 = static_cast<int>(std::floor(srcX));
        const int y0 = static_cast<int>(std::floor(srcY));
        const int x1 = std::min(x0 + 1, width - 1);
        const int y1 = std::min(y0 + 1, height - 1);
        const double fx = srcX - static_cast<double>(x0);
        const double fy = srcY - static_cast<double>(y0);

        auto isInsideDiamond = [&](int x, int y) {
            if (y < 0 || y >= height || x < 0 || x >= width) {
                return false;
            }
            const auto [start, end] = rowBounds(y);
            return x >= start && x < end;
        };
        auto pixelAt = [&](int x, int y, int channel) -> double {
            const size_t idx =
                (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3
                + static_cast<size_t>(channel);
            return static_cast<double>(rgb[idx]);
        };

        for (int channel = 0; channel < 3; ++channel) {
            double weightedSum = 0.0;
            double weightSum = 0.0;
            const struct {
                int x;
                int y;
                double weight;
            } taps[4] = {
                {x0, y0, (1.0 - fx) * (1.0 - fy)},
                {x1, y0, fx * (1.0 - fy)},
                {x0, y1, (1.0 - fx) * fy},
                {x1, y1, fx * fy}
            };
            for (const auto &tap : taps) {
                if (tap.weight <= 0.0 || !isInsideDiamond(tap.x, tap.y)) {
                    continue;
                }
                weightedSum += pixelAt(tap.x, tap.y, channel) * tap.weight;
                weightSum += tap.weight;
            }
            out[channel] = weightSum > 0.0
                ? static_cast<float>(weightedSum / weightSum) * codeScale
                : 0.0f;
        }
    };

    scene.width = nativeWidth;
    scene.height = nativeHeight;
    scene.rgb.assign(nativePixelCount * 3, 0.0f);
    constexpr double kSqrt2 = 1.4142135623730951;
    superccd::parallel::forRows(nativeHeight, 8, [&](int y, unsigned) {
        for (int x = 0; x < nativeWidth; ++x) {
            const double diagX = (static_cast<double>(x) + minNativeX) * kSqrt2;
            const double diagY = (static_cast<double>(y) + minNativeY) * kSqrt2;
            const double srcCol = (diagX + diagY) * 0.5;
            const double srcRow = fujiWidth + (diagY - diagX) * 0.5;
            sampleRgb(srcCol, srcRow, scene.rgb.data() +
                (static_cast<size_t>(y) * static_cast<size_t>(nativeWidth) + static_cast<size_t>(x)) * 3);
        }
    });
    return true;
}

void rotateRgb90CW(std::vector<uint16_t> &rgb, int &width, int &height)
{
    if (width <= 0 || height <= 0 ||
        rgb.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 3) {
        return;
    }

    const int srcWidth = width;
    const int srcHeight = height;
    std::vector<uint16_t> rotated(static_cast<size_t>(srcWidth) * static_cast<size_t>(srcHeight) * 3, 0);

    for (int y = 0; y < srcHeight; ++y) {
        for (int x = 0; x < srcWidth; ++x) {
            const int dstX = srcHeight - 1 - y;
            const int dstY = x;
            const size_t srcIdx = (static_cast<size_t>(y) * static_cast<size_t>(srcWidth) + static_cast<size_t>(x)) * 3;
            const size_t dstIdx = (static_cast<size_t>(dstY) * static_cast<size_t>(srcHeight) + static_cast<size_t>(dstX)) * 3;
            rotated[dstIdx + 0] = rgb[srcIdx + 0];
            rotated[dstIdx + 1] = rgb[srcIdx + 1];
            rotated[dstIdx + 2] = rgb[srcIdx + 2];
        }
    }

    rgb.swap(rotated);
    width = srcHeight;
    height = srcWidth;
}

void mergeLinearPlane(const std::vector<uint16_t> &primary,
                      const std::vector<uint16_t> &secondary,
                      double rHeadroomScale,
                      double blendStart,
                      double blendEnd,
                      std::vector<double> &desired,
                      double &maxDesired,
                      double &gainOut)
{
    desired.assign(primary.size(), 0.0);
    maxDesired = 0.0;

    uint16_t white = 0;
    long double sumPrimary = 0.0;
    long double sumSecondary = 0.0;
    for (size_t i = 0; i < primary.size(); ++i) {
        white = std::max(white, primary[i]);
    }

    const double whiteScale = white > 0 ? static_cast<double>(white) : 1.0;
    for (size_t i = 0; i < primary.size(); ++i) {
        const uint16_t s = primary[i];
        const uint16_t r = secondary[i];
        if (s == 0 || r == 0) {
            continue;
        }
        const double normalized = static_cast<double>(s) / whiteScale;
        if (normalized < 0.10 || normalized > 0.60) {
            continue;
        }
        sumPrimary += s;
        sumSecondary += r;
    }

    gainOut = sumSecondary > 0.0 ? static_cast<double>(sumPrimary / sumSecondary) : 1.0;
    gainOut *= rHeadroomScale;

    for (size_t i = 0; i < primary.size(); ++i) {
        const double s = primary[i];
        const double r = secondary[i];
        if (s <= 0.0) {
            continue;
        }

        if (r <= 0.0) {
            desired[i] = s;
            if (s > maxDesired) {
                maxDesired = s;
            }
            continue;
        }

        const double normalized = s / whiteScale;
        const double scaledR = r * gainOut;
        double value = s;
        if (normalized >= blendEnd) {
            value = scaledR;
        } else if (normalized > blendStart) {
            const double t = (normalized - blendStart) / (blendEnd - blendStart);
            value = (1.0 - t) * s + t * scaledR;
        }
        desired[i] = value;
        if (value > maxDesired) {
            maxDesired = value;
        }
    }
}

void composeLinearRgbFromPlanes(const LinearShotPlanes &planes,
                                const std::vector<double> *mergedG1,
                                const std::vector<double> *mergedR,
                                const std::vector<double> *mergedB,
                                const std::vector<double> *mergedG2,
                                double outputScale,
                                std::vector<uint16_t> &rgb,
                                int &outWidth,
                                int &outHeight)
{
    outWidth = planes.expandedWidth * 2;
    outHeight = planes.height * 2;
    rgb.assign(static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight) * 3, 0);

    for (int y = 0; y < outHeight; ++y) {
        const double sy = static_cast<double>(y) * 0.5;
        for (int x = 0; x < outWidth; ++x) {
            const double sx = static_cast<double>(x) * 0.5;
            const double g1 = (mergedG1 ? sampleCompactPhasePlane(*mergedG1, planes.width, planes.height, 1, sx, sy)
                                        : sampleCompactPhasePlane(planes.g1, planes.width, planes.height, 1, sx, sy)) * outputScale;
            const double g2 = (mergedG2 ? sampleCompactPhasePlane(*mergedG2, planes.width, planes.height, 0, sx, sy)
                                        : sampleCompactPhasePlane(planes.g2, planes.width, planes.height, 0, sx, sy)) * outputScale;

            const double gLeft = ((mergedG1 ? sampleCompactPhasePlane(*mergedG1, planes.width, planes.height, 1, sx - 1.0, sy)
                                            : sampleCompactPhasePlane(planes.g1, planes.width, planes.height, 1, sx - 1.0, sy)) +
                                  (mergedG2 ? sampleCompactPhasePlane(*mergedG2, planes.width, planes.height, 0, sx - 1.0, sy)
                                            : sampleCompactPhasePlane(planes.g2, planes.width, planes.height, 0, sx - 1.0, sy))) * 0.5;
            const double gRight = ((mergedG1 ? sampleCompactPhasePlane(*mergedG1, planes.width, planes.height, 1, sx + 1.0, sy)
                                             : sampleCompactPhasePlane(planes.g1, planes.width, planes.height, 1, sx + 1.0, sy)) +
                                   (mergedG2 ? sampleCompactPhasePlane(*mergedG2, planes.width, planes.height, 0, sx + 1.0, sy)
                                             : sampleCompactPhasePlane(planes.g2, planes.width, planes.height, 0, sx + 1.0, sy))) * 0.5;
            const double gUp = ((mergedG1 ? sampleCompactPhasePlane(*mergedG1, planes.width, planes.height, 1, sx, sy - 1.0)
                                          : sampleCompactPhasePlane(planes.g1, planes.width, planes.height, 1, sx, sy - 1.0)) +
                                (mergedG2 ? sampleCompactPhasePlane(*mergedG2, planes.width, planes.height, 0, sx, sy - 1.0)
                                          : sampleCompactPhasePlane(planes.g2, planes.width, planes.height, 0, sx, sy - 1.0))) * 0.5;
            const double gDown = ((mergedG1 ? sampleCompactPhasePlane(*mergedG1, planes.width, planes.height, 1, sx, sy + 1.0)
                                            : sampleCompactPhasePlane(planes.g1, planes.width, planes.height, 1, sx, sy + 1.0)) +
                                  (mergedG2 ? sampleCompactPhasePlane(*mergedG2, planes.width, planes.height, 0, sx, sy + 1.0)
                                            : sampleCompactPhasePlane(planes.g2, planes.width, planes.height, 0, sx, sy + 1.0))) * 0.5;
            const double gradH = std::abs(gRight - gLeft);
            const double gradV = std::abs(gDown - gUp);
            const bool preferHorizontal = gradV > gradH;

            const double r = (mergedR ? sampleCompactPhasePlaneDirectional(*mergedR, planes.width, planes.height, 1, sx, sy, preferHorizontal)
                                      : sampleCompactPhasePlaneDirectional(planes.r, planes.width, planes.height, 1, sx, sy, preferHorizontal)) * outputScale;
            const double b = (mergedB ? sampleCompactPhasePlaneDirectional(*mergedB, planes.width, planes.height, 0, sx, sy, preferHorizontal)
                                      : sampleCompactPhasePlaneDirectional(planes.b, planes.width, planes.height, 0, sx, sy, preferHorizontal)) * outputScale;

            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(outWidth) + static_cast<size_t>(x)) * 3;
            rgb[idx + 0] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(r + 0.5), 0, 65535));
            rgb[idx + 1] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(((g1 + g2) * 0.5) + 0.5), 0, 65535));
            rgb[idx + 2] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(b + 0.5), 0, 65535));
        }
    }
}

void suppressLinearRgbColorFringing(std::vector<uint16_t> &rgb,
                                    int width,
                                    int height,
                                    double strength)
{
    if (strength <= 0.0) {
        return;
    }
    strength = std::clamp(strength, 0.0, 1.0);
    if (width <= 2 || height <= 2 || rgb.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 3) {
        return;
    }

    std::vector<uint16_t> source = rgb;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
            const double centerG = static_cast<double>(source[idx + 1]);
            const double centerDr = static_cast<double>(source[idx + 0]) - centerG;
            const double centerDb = static_cast<double>(source[idx + 2]) - centerG;
            const double edgeThreshold = std::max(512.0, centerG * 0.025);

            double sumDr = 0.0;
            double sumDb = 0.0;
            double sumW = 0.0;

            static const int horizontalWeights[5] = {1, 3, 6, 3, 1};
            for (int kx = -2; kx <= 2; ++kx) {
                const int nx = std::clamp(x + kx, 0, width - 1);
                const size_t nidx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(nx)) * 3;
                const double neighborG = static_cast<double>(source[nidx + 1]);
                if (std::abs(neighborG - centerG) > edgeThreshold) {
                    continue;
                }

                const double weight = static_cast<double>(horizontalWeights[kx + 2]);
                const double neighborDr = static_cast<double>(source[nidx + 0]) - neighborG;
                const double neighborDb = static_cast<double>(source[nidx + 2]) - neighborG;
                sumDr += neighborDr * weight;
                sumDb += neighborDb * weight;
                sumW += weight;
            }

            for (int ky = -1; ky <= 1; ++ky) {
                if (ky == 0) {
                    continue;
                }
                const int ny = std::clamp(y + ky, 0, height - 1);
                const size_t nidx = (static_cast<size_t>(ny) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3;
                const double neighborG = static_cast<double>(source[nidx + 1]);
                if (std::abs(neighborG - centerG) > edgeThreshold) {
                    continue;
                }

                const double weight = 1.0;
                const double neighborDr = static_cast<double>(source[nidx + 0]) - neighborG;
                const double neighborDb = static_cast<double>(source[nidx + 2]) - neighborG;
                sumDr += neighborDr * weight;
                sumDb += neighborDb * weight;
                sumW += weight;
            }

            const double filteredDr = sumW > 0.0 ? (sumDr / sumW) : centerDr;
            const double filteredDb = sumW > 0.0 ? (sumDb / sumW) : centerDb;
            const double mixedDr = (1.0 - strength) * centerDr + strength * filteredDr;
            const double mixedDb = (1.0 - strength) * centerDb + strength * filteredDb;
            rgb[idx + 0] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(centerG + mixedDr + 0.5), 0, 65535));
            rgb[idx + 2] = static_cast<uint16_t>(std::clamp<int>(static_cast<int>(centerG + mixedDb + 0.5), 0, 65535));
        }
    }
}

bool readSelectedShotLinearPlanes12MP(const QString &inputPath,
                                      int shotSelect,
                                      LinearShotPlanes &planes,
                                      SuperCCDMetadata &metadata,
                                      QString &error)
{
    // LibRaw is large enough to overflow the default macOS worker-thread stack.
    // Keep it off the stack because this function can run through std::async.
    auto rawStorage = std::make_unique<LibRaw>();
    LibRaw &raw = *rawStorage;
    raw.imgdata.rawparams.shot_select = static_cast<unsigned>(shotSelect);

    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    populateBasicMetadata(raw, metadata);

    result = raw.raw2image();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.image == nullptr) {
        error = QStringLiteral("Unable to access Fuji-rotated image buffer.");
        return false;
    }

    const int activeW = raw.imgdata.sizes.width;
    const int activeH = raw.imgdata.sizes.height;
    const int analysisWidth = activeW - (activeW % 2);
    const int analysisHeight = activeH - (activeH % 2);
    const int fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;

    int minDiagX = INT_MAX;
    int minDiagY = INT_MAX;
    int maxDiagX = -1;
    int maxDiagY = -1;

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(activeW) + static_cast<size_t>(x);
            for (int c = 0; c < 4; ++c) {
                if (raw.imgdata.image[srcIdx][c] == 0) {
                    continue;
                }
                const int diagX = (x + y) >> 1;
                const int diagY = ((y - x) >> 1) + fujiWidth;
                if (diagX < minDiagX) minDiagX = diagX;
                if (diagY < minDiagY) minDiagY = diagY;
                if (diagX > maxDiagX) maxDiagX = diagX;
                if (diagY > maxDiagY) maxDiagY = diagY;
            }
        }
    }

    if (minDiagX > maxDiagX || minDiagY > maxDiagY) {
        error = QStringLiteral("Unable to derive 12MP linear bounds.");
        return false;
    }

    const int diagWidth = maxDiagX - minDiagX + 1;
    const int diagHeight = maxDiagY - minDiagY + 1;
    const int planeWidth = ((diagWidth + 1) / 2) * 2;
    const int compactPlaneWidth = planeWidth / 2;

    std::vector<uint16_t> compactG1(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactR(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactB(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactG2(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskG1(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskR(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskB(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskG2(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(activeW) + static_cast<size_t>(x);
            const int diagX = ((x + y) >> 1) - minDiagX;
            const int diagY = (((y - x) >> 1) + fujiWidth) - minDiagY;
            if (diagX < 0 || diagX >= diagWidth || diagY < 0 || diagY >= diagHeight) {
                continue;
            }

            for (int c = 0; c < 4; ++c) {
                const uint16_t sample = raw.imgdata.image[srcIdx][c];
                if (sample == 0) {
                    continue;
                }

                std::vector<uint16_t> *plane = nullptr;
                std::vector<uint8_t> *mask = nullptr;
                int phaseBase = 0;
                switch (c) {
                case 3:
                    plane = &compactG1;
                    mask = &maskG1;
                    phaseBase = 1;
                    break;
                case 2:
                    plane = &compactB;
                    mask = &maskB;
                    phaseBase = 0;
                    break;
                case 0:
                    plane = &compactR;
                    mask = &maskR;
                    phaseBase = 1;
                    break;
                case 1:
                    plane = &compactG2;
                    mask = &maskG2;
                    phaseBase = 0;
                    break;
                default:
                    continue;
                }

                const int rowParity = diagY & 1;
                const int expectedParity = ((rowParity & 1) == 0) ? phaseBase : (1 - phaseBase);
                if ((diagX & 1) != expectedParity) {
                    continue;
                }

                const int compactX = (diagX - expectedParity) / 2;
                if (compactX < 0 || compactX >= compactPlaneWidth) {
                    continue;
                }

                const size_t dstIdx = static_cast<size_t>(diagY) * static_cast<size_t>(compactPlaneWidth) +
                                      static_cast<size_t>(compactX);
                (*plane)[dstIdx] = sample;
                (*mask)[dstIdx] = 1;
            }
        }
    }

    fillSparsePlane(compactG1, maskG1, compactPlaneWidth, diagHeight);
    fillSparsePlane(compactR, maskR, compactPlaneWidth, diagHeight);
    fillSparsePlane(compactB, maskB, compactPlaneWidth, diagHeight);
    fillSparsePlane(compactG2, maskG2, compactPlaneWidth, diagHeight);

    planes.g1 = std::move(compactG1);
    planes.r = std::move(compactR);
    planes.b = std::move(compactB);
    planes.g2 = std::move(compactG2);
    planes.width = compactPlaneWidth;
    planes.height = diagHeight;
    planes.expandedWidth = planeWidth;

    logProcessing("readSelectedShotLinearPlanes12MP completed: shot=%d planeWidth=%d planeHeight=%d outWidth=%d outHeight=%d",
                  shotSelect,
                  planeWidth,
                  diagHeight,
                  planeWidth * 2,
                  diagHeight * 2);
    return true;
}

void downsampleCfaAndChannels(const std::vector<uint16_t> &sourceCfa,
                              const std::vector<uint8_t> &sourceChannels,
                              int sourceWidth,
                              int sourceHeight,
                              int factor,
                              std::vector<uint16_t> &downCfa,
                              std::vector<uint8_t> &downChannels,
                              int &downWidth,
                              int &downHeight)
{
    if (factor < 2) {
        downCfa = sourceCfa;
        downChannels = sourceChannels;
        downWidth = sourceWidth;
        downHeight = sourceHeight;
        return;
    }

    downWidth = sourceWidth / factor;
    downHeight = sourceHeight / factor;
    downCfa.assign(static_cast<size_t>(downWidth) * static_cast<size_t>(downHeight), 0);
    downChannels.assign(static_cast<size_t>(downWidth) * static_cast<size_t>(downHeight), 0xFF);

    for (int y = 0; y < downHeight; ++y) {
        const int srcY = std::min(sourceHeight - 1, y * factor + (y & 1));
        for (int x = 0; x < downWidth; ++x) {
            const int srcX = std::min(sourceWidth - 1, x * factor + (x & 1));
            const size_t srcIdx = static_cast<size_t>(srcY) * static_cast<size_t>(sourceWidth) + static_cast<size_t>(srcX);
            const size_t dstIdx = static_cast<size_t>(y) * static_cast<size_t>(downWidth) + static_cast<size_t>(x);
            downCfa[dstIdx] = sourceCfa[srcIdx];
            downChannels[dstIdx] = sourceChannels[srcIdx];
        }
    }
}

PairStats computePairStats(const ushort *rawImage,
                           int rawWidth,
                           int leftMargin,
                           int topMargin,
                           int visibleWidth,
                           int visibleHeight,
                           int dx,
                           int dy)
{
    long double sumA = 0.0;
    long double sumB = 0.0;
    long double sumAA = 0.0;
    long double sumBB = 0.0;
    long double sumAB = 0.0;
    long double sumRatio = 0.0;
    long double sumAbsDiff = 0.0;
    uint64_t count = 0;

    for (int y = 0; y < visibleHeight; ++y) {
        const int ny = y + dy;
        if (ny < 0 || ny >= visibleHeight) {
            continue;
        }
        for (int x = 0; x < visibleWidth; ++x) {
            const int nx = x + dx;
            if (nx < 0 || nx >= visibleWidth) {
                continue;
            }

            const int rawRowA = y + topMargin;
            const int rawColA = x + leftMargin;
            const int rawRowB = ny + topMargin;
            const int rawColB = nx + leftMargin;
            const uint16_t a = rawImage[static_cast<size_t>(rawRowA) * static_cast<size_t>(rawWidth) +
                                        static_cast<size_t>(rawColA)];
            const uint16_t b = rawImage[static_cast<size_t>(rawRowB) * static_cast<size_t>(rawWidth) +
                                        static_cast<size_t>(rawColB)];
            if (a == 0 || b == 0) {
                continue;
            }

            count++;
            sumA += a;
            sumB += b;
            sumAA += static_cast<long double>(a) * static_cast<long double>(a);
            sumBB += static_cast<long double>(b) * static_cast<long double>(b);
            sumAB += static_cast<long double>(a) * static_cast<long double>(b);
            const uint16_t hi = a > b ? a : b;
            const uint16_t lo = a > b ? b : a;
            if (lo > 0) {
                sumRatio += static_cast<long double>(hi) / static_cast<long double>(lo);
            }
            sumAbsDiff += std::abs(static_cast<int>(a) - static_cast<int>(b));
        }
    }

    PairStats stats;
    stats.count = count;
    if (count == 0) {
        return stats;
    }

    const long double countLd = static_cast<long double>(count);
    stats.meanA = static_cast<double>(sumA / countLd);
    stats.meanB = static_cast<double>(sumB / countLd);
    stats.meanRatio = static_cast<double>(sumRatio / countLd);
    stats.meanAbsDiff = static_cast<double>(sumAbsDiff / countLd);

    const long double cov = (sumAB / countLd) - (sumA / countLd) * (sumB / countLd);
    const long double varA = (sumAA / countLd) - (sumA / countLd) * (sumA / countLd);
    const long double varB = (sumBB / countLd) - (sumB / countLd) * (sumB / countLd);
    if (varA > 0.0 && varB > 0.0) {
        stats.corr = static_cast<double>(cov / std::sqrt(varA * varB));
    }
    return stats;
}

PairStats computePairStatsSameColor(LibRaw &raw,
                                    const ushort *rawImage,
                                    int rawWidth,
                                    int leftMargin,
                                    int topMargin,
                                    int visibleWidth,
                                    int visibleHeight,
                                    int dx,
                                    int dy,
                                    int colorFilter)
{
    long double sumA = 0.0;
    long double sumB = 0.0;
    long double sumAA = 0.0;
    long double sumBB = 0.0;
    long double sumAB = 0.0;
    long double sumRatio = 0.0;
    long double sumAbsDiff = 0.0;
    uint64_t count = 0;

    for (int y = 0; y < visibleHeight; ++y) {
        const int ny = y + dy;
        if (ny < 0 || ny >= visibleHeight) {
            continue;
        }
        for (int x = 0; x < visibleWidth; ++x) {
            const int nx = x + dx;
            if (nx < 0 || nx >= visibleWidth) {
                continue;
            }

            const int rawRowA = y + topMargin;
            const int rawColA = x + leftMargin;
            const int rawRowB = ny + topMargin;
            const int rawColB = nx + leftMargin;
            const int colorA = raw.COLOR(rawRowA, rawColA);
            const int colorB = raw.COLOR(rawRowB, rawColB);
            if (colorA != colorB) {
                continue;
            }
            if (colorFilter >= 0 && colorA != colorFilter) {
                continue;
            }

            const uint16_t a = rawImage[static_cast<size_t>(rawRowA) * static_cast<size_t>(rawWidth) +
                                        static_cast<size_t>(rawColA)];
            const uint16_t b = rawImage[static_cast<size_t>(rawRowB) * static_cast<size_t>(rawWidth) +
                                        static_cast<size_t>(rawColB)];
            if (a == 0 || b == 0) {
                continue;
            }

            count++;
            sumA += a;
            sumB += b;
            sumAA += static_cast<long double>(a) * static_cast<long double>(a);
            sumBB += static_cast<long double>(b) * static_cast<long double>(b);
            sumAB += static_cast<long double>(a) * static_cast<long double>(b);
            const uint16_t hi = a > b ? a : b;
            const uint16_t lo = a > b ? b : a;
            if (lo > 0) {
                sumRatio += static_cast<long double>(hi) / static_cast<long double>(lo);
            }
            sumAbsDiff += std::abs(static_cast<int>(a) - static_cast<int>(b));
        }
    }

    PairStats stats;
    stats.count = count;
    if (count == 0) {
        return stats;
    }

    const long double countLd = static_cast<long double>(count);
    stats.meanA = static_cast<double>(sumA / countLd);
    stats.meanB = static_cast<double>(sumB / countLd);
    stats.meanRatio = static_cast<double>(sumRatio / countLd);
    stats.meanAbsDiff = static_cast<double>(sumAbsDiff / countLd);

    const long double cov = (sumAB / countLd) - (sumA / countLd) * (sumB / countLd);
    const long double varA = (sumAA / countLd) - (sumA / countLd) * (sumA / countLd);
    const long double varB = (sumBB / countLd) - (sumB / countLd) * (sumB / countLd);
    if (varA > 0.0 && varB > 0.0) {
        stats.corr = static_cast<double>(cov / std::sqrt(varA * varB));
    }
    return stats;
}

void logNativePairDirectionStats(const ushort *rawImage,
                                 int rawWidth,
                                 int leftMargin,
                                 int topMargin,
                                 int visibleWidth,
                                 int visibleHeight)
{
    struct DirectionSpec {
        const char *name;
        int dx;
        int dy;
    };
    const DirectionSpec directions[] = {
        {"right", 1, 0},
        {"down", 0, 1},
        {"down_right", 1, 1},
        {"down_left", -1, 1},
        {"right2", 2, 0},
        {"down2", 0, 2},
        {"diag_far_right", 2, 1},
        {"diag_far_left", -2, 1},
    };

    for (const DirectionSpec &direction : directions) {
        const PairStats stats = computePairStats(rawImage,
                                                 rawWidth,
                                                 leftMargin,
                                                 topMargin,
                                                 visibleWidth,
                                                 visibleHeight,
                                                 direction.dx,
                                                 direction.dy);
        logProcessing("Native pair stats %s dx=%d dy=%d count=%llu meanA=%.2f meanB=%.2f meanRatio=%.4f meanAbsDiff=%.2f corr=%.6f",
                      direction.name,
                      direction.dx,
                      direction.dy,
                      static_cast<unsigned long long>(stats.count),
                      stats.meanA,
                      stats.meanB,
                      stats.meanRatio,
                      stats.meanAbsDiff,
                      stats.corr);
    }
}

void logNativeSameColorPairDirectionStats(LibRaw &raw,
                                          const ushort *rawImage,
                                          int rawWidth,
                                          int leftMargin,
                                          int topMargin,
                                          int visibleWidth,
                                          int visibleHeight)
{
    struct DirectionSpec {
        const char *name;
        int dx;
        int dy;
    };
    const DirectionSpec directions[] = {
        {"right", 1, 0},
        {"down", 0, 1},
        {"down_right", 1, 1},
        {"down_left", -1, 1},
        {"right2", 2, 0},
        {"down2", 0, 2},
        {"diag_far_right", 2, 1},
        {"diag_far_left", -2, 1},
    };
    const char *colorNames[] = {"R", "G1", "B", "G2"};

    for (const DirectionSpec &direction : directions) {
        const PairStats allStats = computePairStatsSameColor(raw,
                                                             rawImage,
                                                             rawWidth,
                                                             leftMargin,
                                                             topMargin,
                                                             visibleWidth,
                                                             visibleHeight,
                                                             direction.dx,
                                                             direction.dy,
                                                             -1);
        logProcessing("Same-color pair stats all %s dx=%d dy=%d count=%llu meanRatio=%.4f meanAbsDiff=%.2f corr=%.6f",
                      direction.name,
                      direction.dx,
                      direction.dy,
                      static_cast<unsigned long long>(allStats.count),
                      allStats.meanRatio,
                      allStats.meanAbsDiff,
                      allStats.corr);

        for (int color = 0; color < 4; ++color) {
            const PairStats colorStats = computePairStatsSameColor(raw,
                                                                   rawImage,
                                                                   rawWidth,
                                                                   leftMargin,
                                                                   topMargin,
                                                                   visibleWidth,
                                                                   visibleHeight,
                                                                   direction.dx,
                                                                   direction.dy,
                                                                   color);
            logProcessing("Same-color pair stats %s %s dx=%d dy=%d count=%llu meanRatio=%.4f meanAbsDiff=%.2f corr=%.6f",
                          colorNames[color],
                          direction.name,
                          direction.dx,
                          direction.dy,
                          static_cast<unsigned long long>(colorStats.count),
                          colorStats.meanRatio,
                          colorStats.meanAbsDiff,
                          colorStats.corr);
        }
    }
}

void fillSparsePlane(std::vector<uint16_t> &plane,
                     const std::vector<uint8_t> &mask,
                     int planeWidth,
                     int planeHeight)
{
    const int diagonalOffsets[4][2] = {
        {-1, -1}, {1, -1}, {-1, 1}, {1, 1}
    };
    const int horizontalOffsets[2][2] = {
        {-1, 0}, {1, 0}
    };
    const int verticalOffsets[2][2] = {
        {0, -1}, {0, 1}
    };

    for (int y = 0; y < planeHeight; ++y) {
        for (int x = 0; x < planeWidth; ++x) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(planeWidth) +
                               static_cast<size_t>(x);
            if (mask[idx]) {
                continue;
            }

            uint16_t value = averageSamples(plane, mask, planeWidth, planeHeight,
                                            diagonalOffsets, 4, x, y);
            if (value == 0) {
                value = averageSamples(plane, mask, planeWidth, planeHeight,
                                       horizontalOffsets, 2, x, y);
            }
            if (value == 0) {
                value = averageSamples(plane, mask, planeWidth, planeHeight,
                                       verticalOffsets, 2, x, y);
            }
            plane[idx] = value;
        }
    }
}
}

bool SuperCCDProcessor::readMetadata(const QString &inputPath,
                                     SuperCCDMetadata &metadata,
                                     QString *error)
{
    metadata = SuperCCDMetadata{};

    if (isF200ExrRaw(inputPath)) {
        return superccd::f200exr::readListInfo(inputPath, metadata, nullptr, error);
    }

    LibRaw raw;
    const int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        if (error) {
            *error = QString::fromUtf8(libraw_strerror(result));
        }
        return false;
    }

    const int unpackResult = raw.unpack();
    if (unpackResult != LIBRAW_SUCCESS) {
        if (error) {
            *error = QString::fromUtf8(libraw_strerror(unpackResult));
        }
        raw.recycle();
        return false;
    }

    populateBasicMetadata(raw, metadata);
    raw.recycle();
    return true;
}

bool SuperCCDProcessor::copyExifMetadata(const QString &inputPath,
                                         const QString &outputPath,
                                         QString *error)
{
    if (isF200ExrDump(inputPath)) {
        // The dump has no EXIF of its own; the camera JPEG of the shot does.
        const QString jpegPath = superccd::f200exr::findCompanionJpeg(inputPath);
        if (jpegPath.isEmpty()) {
            if (error) {
                *error = QStringLiteral("No companion JPEG to copy EXIF from.");
            }
            return false;
        }
        return copyExifMetadata(jpegPath, outputPath, error);
    }

#ifdef __APPLE__
    const QString suffix = QFileInfo(outputPath).suffix().toLower();
    if (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg") ||
        suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        SuperCCDMetadata metadata;
        QString metadataError;
        if (readMetadata(inputPath, metadata, &metadataError)) {
            QString nativeError;
            if (writeImageMetadataWithImageIO(outputPath, metadata, &nativeError)) {
                return true;
            }
            logProcessing("copyExifMetadata: ImageIO metadata write failed for %s -> %s ('%s')",
                          inputPath.toUtf8().constData(),
                          outputPath.toUtf8().constData(),
                          nativeError.left(200).toUtf8().constData());
        } else {
            logProcessing("copyExifMetadata: readMetadata failed before ImageIO metadata write for %s ('%s')",
                          inputPath.toUtf8().constData(),
                          metadataError.left(200).toUtf8().constData());
        }
    }
#endif

    const QString exifTool = findExifToolExecutable();
    if (exifTool.isEmpty()) {
        if (error) {
            *error = QStringLiteral("exiftool not found");
        }
        return false;
    }

    const QStringList copyArguments = {
        QStringLiteral("-overwrite_original_in_place"),
        QStringLiteral("-m"),
        QStringLiteral("-tagsFromFile"),
        inputPath,
        QStringLiteral("-EXIF:Make"),
        QStringLiteral("-EXIF:Model"),
        QStringLiteral("-EXIF:LensModel"),
        QStringLiteral("-EXIF:FocalLength"),
        QStringLiteral("-EXIF:FNumber"),
        QStringLiteral("-EXIF:ExposureTime"),
        QStringLiteral("-EXIF:ISO"),
        QStringLiteral("-EXIF:DateTimeOriginal"),
        QStringLiteral("-EXIF:CreateDate"),
        QStringLiteral("-EXIF:ModifyDate"),
        outputPath
    };

    QProcess process;
    process.start(exifTool, copyArguments);
    if (!process.waitForFinished(15000) ||
        process.exitStatus() != QProcess::NormalExit ||
        process.exitCode() != 0) {
        const QString firstStderrText = QString::fromUtf8(process.readAllStandardError()).trimmed();
        const QString firstStdoutText = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
        logProcessing("copyExifMetadata: exiftool tag copy failed for %s -> %s (code=%d, stderr='%s', stdout='%s')",
                      inputPath.toUtf8().constData(),
                      outputPath.toUtf8().constData(),
                      process.exitCode(),
                      firstStderrText.left(200).toUtf8().constData(),
                      firstStdoutText.left(200).toUtf8().constData());

        SuperCCDMetadata metadata;
        QString metadataError;
        if (!readMetadata(inputPath, metadata, &metadataError)) {
            if (error) {
                *error = firstStderrText.isEmpty()
                    ? QStringLiteral("exiftool failed with exit code %1").arg(process.exitCode())
                    : firstStderrText;
            }
            return false;
        }

        QStringList fallbackArguments = {
            QStringLiteral("-overwrite_original_in_place"),
            QStringLiteral("-m")
        };

        auto appendStringTag = [&fallbackArguments](const QString &tag, const QString &value) {
            const QString trimmed = value.trimmed();
            if (!trimmed.isEmpty()) {
                fallbackArguments.append(tag + QStringLiteral("=") + trimmed);
            }
        };
        auto appendNumericTag = [&fallbackArguments](const QString &tag, double value) {
            if (value > 0.0) {
                fallbackArguments.append(tag + QStringLiteral("=") + QString::number(value, 'g', 12));
            }
        };

        appendStringTag(QStringLiteral("-EXIF:Make"), metadata.make);
        appendStringTag(QStringLiteral("-EXIF:Model"), metadata.model);
        appendStringTag(QStringLiteral("-EXIF:LensModel"), metadata.lensModel);
        appendNumericTag(QStringLiteral("-EXIF:FocalLength"), metadata.focalLength);
        appendNumericTag(QStringLiteral("-EXIF:FNumber"), metadata.aperture);
        appendNumericTag(QStringLiteral("-EXIF:ExposureTime"), metadata.shutter);
        if (metadata.iso > 0) {
            fallbackArguments.append(QStringLiteral("-EXIF:ISO=") + QString::number(metadata.iso));
        }
        appendStringTag(QStringLiteral("-EXIF:DateTimeOriginal"), metadata.dateTime);
        appendStringTag(QStringLiteral("-EXIF:CreateDate"), metadata.dateTime);
        appendStringTag(QStringLiteral("-EXIF:ModifyDate"), metadata.dateTime);
        fallbackArguments.append(outputPath);

        QProcess fallbackProcess;
        fallbackProcess.start(exifTool, fallbackArguments);
        if (!fallbackProcess.waitForFinished(15000) ||
            fallbackProcess.exitStatus() != QProcess::NormalExit ||
            fallbackProcess.exitCode() != 0) {
            const QString fallbackStderrText = QString::fromUtf8(fallbackProcess.readAllStandardError()).trimmed();
            const QString fallbackStdoutText = QString::fromUtf8(fallbackProcess.readAllStandardOutput()).trimmed();
            logProcessing("copyExifMetadata: exiftool metadata fallback failed for %s -> %s (code=%d, stderr='%s', stdout='%s')",
                          inputPath.toUtf8().constData(),
                          outputPath.toUtf8().constData(),
                          fallbackProcess.exitCode(),
                          fallbackStderrText.left(200).toUtf8().constData(),
                          fallbackStdoutText.left(200).toUtf8().constData());
            if (error) {
                *error = fallbackStderrText.isEmpty()
                    ? (firstStderrText.isEmpty()
                        ? QStringLiteral("exiftool failed with exit code %1").arg(fallbackProcess.exitCode())
                        : firstStderrText)
                    : fallbackStderrText;
            }
            return false;
        }
    }

    return true;
}

bool SuperCCDProcessor::extractEmbeddedThumbnail(const QString &inputPath,
                                                 QImage &thumbnail,
                                                 QString *error)
{
    thumbnail = QImage();

    if (isF200ExrRaw(inputPath)) {
        SuperCCDMetadata metadata;
        return superccd::f200exr::readListInfo(inputPath, metadata, &thumbnail, error) &&
            !thumbnail.isNull();
    }

    LibRaw raw;
    int ret = raw.open_file(inputPath.toUtf8().constData());
    if (ret != LIBRAW_SUCCESS) {
        if (error) {
            *error = QStringLiteral("Unable to open RAF for thumbnail extraction: %1")
                         .arg(QString::fromUtf8(libraw_strerror(ret)));
        }
        return false;
    }

    const int thumbCount = std::max(1, raw.imgdata.thumbs_list.thumbcount);
    int bestArea = -1;
    for (int i = 0; i < thumbCount; ++i) {
        ret = (i == 0) ? raw.unpack_thumb() : raw.unpack_thumb_ex(i);
        if (ret != LIBRAW_SUCCESS) {
            continue;
        }

        int thumbErr = LIBRAW_SUCCESS;
        libraw_processed_image_t *thumb = raw.dcraw_make_mem_thumb(&thumbErr);
        if (!thumb || thumbErr != LIBRAW_SUCCESS) {
            if (thumb) {
                LibRaw::dcraw_clear_mem(thumb);
            }
            continue;
        }

        QImage candidate = qImageFromLibRawProcessedThumb(thumb);
        LibRaw::dcraw_clear_mem(thumb);
        if (!candidate.isNull()) {
            const int area = candidate.width() * candidate.height();
            if (area > bestArea) {
                bestArea = area;
                thumbnail = candidate;
            }
        }
    }

    raw.recycle();

    if (thumbnail.isNull()) {
        // Try direct JPEG extraction from RAF file first (doesn't require external tools)
        QString directErr;
        thumbnail = extractEmbeddedJpegFromRaf(inputPath, &directErr);
        if (!thumbnail.isNull()) {
            return true;
        }
        logProcessing("extractEmbeddedThumbnail: direct JPEG extraction failed ('%s') for %s, trying exiftool",
                      directErr.toUtf8().constData(), inputPath.toUtf8().constData());
        
        // Fall back to exiftool if direct extraction failed
        QString exifErr;
        thumbnail = extractThumbnailWithExifTool(inputPath, &exifErr);
        if (!thumbnail.isNull()) {
            return true;
        }
        if (error) {
            if (!directErr.isEmpty()) {
                *error = QStringLiteral("RAF thumbnail extraction failed: direct=%1, exiftool=%2")
                             .arg(directErr)
                             .arg(exifErr);
            } else if (!exifErr.isEmpty()) {
                *error = QStringLiteral("RAF thumbnail extraction failed: %1").arg(exifErr);
            } else {
                *error = QStringLiteral("RAF thumbnail extraction failed.");
            }
        }
        return false;
    }

    return true;
}

bool SuperCCDProcessor::process(const QString &inputPath,
                                const QString &outputPath,
                                const ConversionSettings &settings,
                                QString &error)
{
    logProcessing("process start: %s -> %s", inputPath.toUtf8().constData(), outputPath.toUtf8().constData());
    if (isF200ExrRaw(inputPath)) {
        if (outputPath.endsWith(QLatin1String(".raf"), Qt::CaseInsensitive)) {
            return exportRaf(inputPath, outputPath, error);
        }
        return processF200(inputPath, outputPath, settings, error);
    }
    const char *modeLabel = "6MP CFA";
    switch (settings.exportMode) {
    case ExportMode::RawCfa6MP:
        modeLabel = "6MP CFA";
        break;
    case ExportMode::Linear12MPExperimental:
        modeLabel = "12MP linear experimental";
        break;
    }
    logProcessing("Selected-shot export mode: %s", modeLabel);

    if (settings.exportMode == ExportMode::Linear12MPExperimental) {
        LinearShotPlanes sPlanes;
        LinearShotPlanes rPlanes;
        SuperCCDMetadata metadata;
        SuperCCDMetadata rMetadata;
        if (!readSelectedShotLinearPlanes12MP(inputPath, 0, sPlanes, metadata, error)) {
            return false;
        }
        if (!readSelectedShotLinearPlanes12MP(inputPath, 1, rPlanes, rMetadata, error)) {
            return false;
        }
        if (metadata.embeddedThumbnail.isNull()) {
            extractEmbeddedThumbnail(inputPath, metadata.embeddedThumbnail, nullptr);
        }
        if (sPlanes.width != rPlanes.width || sPlanes.height != rPlanes.height) {
            error = QStringLiteral("S and R linear plane dimensions do not match.");
            return false;
        }

        std::vector<double> mergedG1;
        std::vector<double> mergedR;
        std::vector<double> mergedB;
        std::vector<double> mergedG2;
        double gainG1 = 1.0;
        double gainR = 1.0;
        double gainB = 1.0;
        double gainG2 = 1.0;
        double maxG1 = 0.0;
        double maxR = 0.0;
        double maxB = 0.0;
        double maxG2 = 0.0;
        mergeLinearPlane(sPlanes.g1, rPlanes.g1, settings.rHeadroomScale, 0.95, 0.995, mergedG1, maxG1, gainG1);
        mergeLinearPlane(sPlanes.r, rPlanes.r, settings.rHeadroomScale, 0.95, 0.995, mergedR, maxR, gainR);
        mergeLinearPlane(sPlanes.b, rPlanes.b, settings.rHeadroomScale, 0.95, 0.995, mergedB, maxB, gainB);
        mergeLinearPlane(sPlanes.g2, rPlanes.g2, settings.rHeadroomScale, 0.95, 0.995, mergedG2, maxG2, gainG2);

        double outputScale = 1.0;
        const double maxDesired = std::max(std::max(maxG1, maxR), std::max(maxB, maxG2));
        if (maxDesired > 65535.0) {
            outputScale = 65535.0 / maxDesired;
        }
        logProcessing("12MP linear merge gains: g1=%0.5f r=%0.5f b=%0.5f g2=%0.5f maxDesired=%0.2f outputScale=%0.6f",
                      gainG1, gainR, gainB, gainG2, maxDesired, outputScale);

        std::vector<uint16_t> sRgb;
        std::vector<uint16_t> rRgb;
        std::vector<uint16_t> mergedRgb;
        int sWidth = 0;
        int sHeight = 0;
        int rWidth = 0;
        int rHeight = 0;
        int mergedWidth = 0;
        int mergedHeight = 0;
        composeLinearRgbFromPlanes(sPlanes, nullptr, nullptr, nullptr, nullptr, 1.0, sRgb, sWidth, sHeight);
        composeLinearRgbFromPlanes(rPlanes, nullptr, nullptr, nullptr, nullptr, 1.0, rRgb, rWidth, rHeight);
        if (sWidth != rWidth || sHeight != rHeight) {
            error = QStringLiteral("Linear RGB output dimensions do not match.");
            return false;
        }
        composeLinearRgbFromPlanes(sPlanes, &mergedG1, &mergedR, &mergedB, &mergedG2, outputScale, mergedRgb, mergedWidth, mergedHeight);
        if (sWidth != mergedWidth || sHeight != mergedHeight) {
            error = QStringLiteral("Merged linear RGB output dimensions do not match.");
            return false;
        }
        suppressLinearRgbColorFringing(sRgb, sWidth, sHeight, settings.linearChromaSuppression);
        suppressLinearRgbColorFringing(rRgb, rWidth, rHeight, settings.linearChromaSuppression);
        suppressLinearRgbColorFringing(mergedRgb, mergedWidth, mergedHeight, settings.linearChromaSuppression);
        rotateRgb90CW(sRgb, sWidth, sHeight);
        rotateRgb90CW(rRgb, rWidth, rHeight);
        rotateRgb90CW(mergedRgb, mergedWidth, mergedHeight);
        if (sWidth != rWidth || sHeight != rHeight || sWidth != mergedWidth || sHeight != mergedHeight) {
            error = QStringLiteral("Rotated linear RGB output dimensions do not match.");
            return false;
        }

        struct OutputSpec {
            const char *suffix;
            const std::vector<uint16_t> *buffer;
        };
        const OutputSpec outputs[] = {
            {"_s_pixels.dng", &sRgb},
            {"_r_pixels.dng", &rRgb},
            {"_sr_merged.dng", &mergedRgb},
        };

        if (!settings.exportPlaneImages) {
            // Only export merged DNG with original filename
            if (!DngWriter::writeLinearDng(outputPath, mergedRgb, sWidth, sHeight, 16, metadata, error)) {
                return false;
            }
        } else {
            // Export all plane images
            for (const OutputSpec &outputSpec : outputs) {
                QString planeOutputPath = outputPath;
                if (planeOutputPath.endsWith(QLatin1String(".dng"), Qt::CaseInsensitive)) {
                    planeOutputPath.chop(4);
                    planeOutputPath += QString::fromLatin1(outputSpec.suffix);
                } else {
                    planeOutputPath += QString::fromLatin1(outputSpec.suffix);
                }
                if (!DngWriter::writeLinearDng(planeOutputPath, *outputSpec.buffer, sWidth, sHeight, 16, metadata, error)) {
                    return false;
                }
            }
        }
        return true;
    }

    if (!ensure6MPCache(inputPath, m_cfaPreviewCache, error)) {
        return false;
    }

    // A DNG stores 16-bit integers, so the merged range is scaled to fill them.
    // The S read noise is at least 2.5 codes at every ISO, so this loses nothing.
    // BaselineExposure then tells raw converters where S white really is: they
    // show the as-shot exposure, with the R headroom intact above it.
    std::vector<float> mergedLinear;
    const superccd::SrMergeStats mergeStats = mergeCached(settings, mergedLinear);
    const double outputRange = std::max(mergeStats.maxValue, 1.0);
    std::vector<uint16_t> mergedSr;
    quantizeMerged(mergedLinear, outputRange, mergedSr);
    mergedLinear = std::vector<float>();
    logProcessing("S+R merge: peak=%.3f (%.2f EV over S white) blended=%zu replaced=%zu",
                  mergeStats.maxValue,
                  std::log2(outputRange),
                  mergeStats.blendedSites,
                  mergeStats.replacedSites);

    QString firstError;
    bool wroteAny = false;

    struct OutputSpec {
        const char *label;
        const char *suffix;
        const std::vector<uint16_t> *buffer;
    };

    const OutputSpec outputs[] = {
        {"S", "_s_pixels.dng", &m_cfaPreviewCache.sCfa},
        {"R", "_r_pixels.dng", &m_cfaPreviewCache.rCfa},
        {"SR", "_sr_merged.dng", &mergedSr},
    };

    // If not exporting plane images, only export merged DNG with original filename
    if (!settings.exportPlaneImages) {
        const OutputSpec &outputSpec = outputs[2]; // SR merged
        SuperCCDMetadata outputMetadata = m_cfaPreviewCache.metadata;
        uint16_t outputWhiteLevel = 0;
        for (uint16_t sample : *outputSpec.buffer) {
            if (sample > outputWhiteLevel) {
                outputWhiteLevel = sample;
            }
        }
        outputMetadata.whiteLevel = std::max<uint16_t>(outputWhiteLevel, 1);
        outputMetadata.baselineExposure = std::log2(outputRange);
        outputMetadata.hasBaselineExposure = true;

        logProcessing("starting DngWriter::writeDng (merged only): %s (%dx%d)",
                      outputPath.toUtf8().constData(),
                      m_cfaPreviewCache.width,
                      m_cfaPreviewCache.height);
        if (!DngWriter::writeDng(outputPath,
                                 *outputSpec.buffer,
                                 m_cfaPreviewCache.width,
                                 m_cfaPreviewCache.height,
                                 m_cfaPreviewCache.bitDepth,
                                 outputMetadata,
                                 error)) {
            logProcessing("writeDng failed for merged output: %s", error.toUtf8().constData());
            return false;
        }
        wroteAny = true;
        logProcessing("DngWriter::writeDng returned successfully for merged output");
    } else {
        for (const OutputSpec &outputSpec : outputs) {
            QString planeOutputPath = outputPath;
            if (planeOutputPath.endsWith(QLatin1String(".dng"), Qt::CaseInsensitive)) {
                planeOutputPath.chop(4);
                planeOutputPath += QString::fromLatin1(outputSpec.suffix);
            } else {
                planeOutputPath += QString::fromLatin1(outputSpec.suffix);
            }

            SuperCCDMetadata outputMetadata = m_cfaPreviewCache.metadata;
            uint16_t outputWhiteLevel = 0;
            for (uint16_t sample : *outputSpec.buffer) {
                if (sample > outputWhiteLevel) {
                    outputWhiteLevel = sample;
                }
            }
            outputMetadata.whiteLevel = std::max<uint16_t>(outputWhiteLevel, 1);
            if (std::strcmp(outputSpec.label, "SR") == 0) {
                outputMetadata.baselineExposure = std::log2(outputRange);
                outputMetadata.hasBaselineExposure = true;
                logProcessing("merged CFA metadata before write: outputWhite=%u baselineExposure=%.6f hasBaselineExposure=%d",
                              outputMetadata.whiteLevel,
                              outputMetadata.baselineExposure,
                              outputMetadata.hasBaselineExposure ? 1 : 0);
            }

            logProcessing("starting DngWriter::writeDng: %s (%dx%d)",
                          planeOutputPath.toUtf8().constData(),
                          m_cfaPreviewCache.width,
                          m_cfaPreviewCache.height);
            if (!DngWriter::writeDng(planeOutputPath,
                                     *outputSpec.buffer,
                                     m_cfaPreviewCache.width,
                                     m_cfaPreviewCache.height,
                                     m_cfaPreviewCache.bitDepth,
                                     outputMetadata,
                                     error)) {
                logProcessing("writeDng failed for %s: %s",
                              outputSpec.label,
                              error.toUtf8().constData());
                if (firstError.isEmpty()) {
                    firstError = error;
                }
                continue;
            }

            wroteAny = true;
            logProcessing("DngWriter::writeDng returned successfully for %s", planeOutputPath.toUtf8().constData());
        }
    }

    if (!wroteAny) {
        error = firstError.isEmpty() ? QStringLiteral("No plane exports succeeded.") : firstError;
        return false;
    }

    return true;
}

superccd::SrMergeStats SuperCCDProcessor::mergeCached(const ConversionSettings &settings,
                                                     std::vector<float> &merged)
{
    CfaPreviewCache &cache = m_cfaPreviewCache;
    superccd::SrMergeParams params;
    params.start = settings.rTransitionStart;
    params.width = settings.rTransitionDelay;
    params.smoothness = settings.rTransitionSmoothness;

    if (settings.rLumaNoiseReduction <= 0.0) {
        cache.denoisedR = std::vector<float>();
        return superccd::mergeSr(cache.sCfa, cache.projectedR, cache.channels, cache.width,
                                 cache.height, cache.calibration, params, cache.nominalWhite,
                                 merged);
    }

    // The filter only runs where R is used, so its result depends on the
    // transition too. Reuse it while none of those settings change.
    const bool stale = cache.denoisedR.empty() ||
        cache.denoisedStrength != settings.rLumaNoiseReduction ||
        cache.denoisedParams.start != params.start ||
        cache.denoisedParams.width != params.width ||
        cache.denoisedParams.smoothness != params.smoothness;
    if (stale) {
        cache.denoisedR = cache.projectedR;
        superccd::denoiseProjectedR(cache.denoisedR, cache.sCfa, cache.channels,
                                    cache.width, cache.height, cache.calibration,
                                    params, cache.metadata.iso,
                                    settings.rLumaNoiseReduction);
        cache.denoisedStrength = settings.rLumaNoiseReduction;
        cache.denoisedParams = params;
    }

    return superccd::mergeSr(cache.sCfa, cache.denoisedR, cache.channels, cache.width,
                             cache.height, cache.calibration, params, cache.nominalWhite,
                             merged);
}

namespace {
// True when two settings develop the same base scene: everything except what
// renderScene applies afterwards (noise reduction, outliers, rotation).
bool sameBaseScene(const ConversionSettings &a, const ConversionSettings &b)
{
    return a.exportMode == b.exportMode && a.previewMethod == b.previewMethod &&
           a.rHeadroomScale == b.rHeadroomScale && a.rTransitionStart == b.rTransitionStart &&
           a.rTransitionDelay == b.rTransitionDelay &&
           a.rTransitionSmoothness == b.rTransitionSmoothness &&
           a.rLumaNoiseReduction == b.rLumaNoiseReduction &&
           a.linearChromaSuppression == b.linearChromaSuppression &&
           a.exportPlaneImages == b.exportPlaneImages && a.f200UseBothSets == b.f200UseBothSets &&
           a.f200JointDemosaic == b.f200JointDemosaic && a.removeDefects == b.removeDefects;
}
} // namespace

bool SuperCCDProcessor::renderScene(const QString &inputPath,
                                    const ConversionSettings &settings,
                                    superccd::SceneImagePtr &sceneOut,
                                    QString &error)
{
    const QFileInfo info(inputPath);
    BaseSceneCache &cache = m_baseScene;
    // The F200EXR develop has no method choice: changing it must not develop again.
    ConversionSettings key = settings;
    if (isF200ExrRaw(inputPath)) {
        key.previewMethod = PreviewMethod::AmazeDebayer;
    }
    const bool cached = cache.scene && cache.path == inputPath &&
                        cache.modified == info.lastModified() && cache.size == info.size() &&
                        cache.defectMapRevision == m_defectMapRevision &&
                        sameBaseScene(cache.settings, key);
    if (!cached) {
        cache = BaseSceneCache();
        std::shared_ptr<superccd::SceneImage> base;
        const bool built = isF200ExrRaw(inputPath)
            ? renderF200BaseScene(inputPath, settings, base, error)
            : renderBaseScene(inputPath, settings, base, error);
        if (!built) {
            return false;
        }
        cache.path = inputPath;
        cache.modified = info.lastModified();
        cache.size = info.size();
        cache.settings = key;
        cache.defectMapRevision = m_defectMapRevision;
        cache.scene = std::move(base);
    }

    QElapsedTimer clock;
    clock.start();
    auto scene = std::make_shared<superccd::SceneImage>(*cache.scene);
    if (settings.correctPreviewOutliers) {
        PreviewPixelCorrection::suppressIsolatedLumaOutliers(scene->rgb, scene->width, scene->height);
    }
    superccd::NoiseReductionReport noise;
    superccd::reduceSceneNoise(*scene, settings.lumaNoiseReduction, settings.chromaNoiseReduction, &noise);
    superccd::rotateScene(*scene, settings.previewRotation);
    superccd::finalizeScene(*scene);
    if (qEnvironmentVariableIsSet("F200EXR_TIMING")) {
        std::fprintf(stderr, "  [timing] %-34s %6.0f ms\n", "scene: noise reduction", noise.milliseconds);
        std::fprintf(stderr, "  [timing] %-34s %6lld ms\n", "scene: copy + NR + rotate + finalize",
                     static_cast<long long>(clock.elapsed()));
    }
    if (settings.lumaNoiseReduction > 0.0 || settings.chromaNoiseReduction > 0.0) {
        logProcessing("noise reduction: luminance %.2f chroma %.2f, measured noise / model Y %.2f "
                      "C %.2f %.2f, %.0f ms%s",
                      settings.lumaNoiseReduction, settings.chromaNoiseReduction,
                      noise.measuredToModel[0], noise.measuredToModel[1], noise.measuredToModel[2],
                      noise.milliseconds, cached ? " (develop reused)" : "");
    }
    sceneOut = std::move(scene);
    return true;
}

bool SuperCCDProcessor::renderBaseScene(const QString &inputPath,
                                        const ConversionSettings &settings,
                                        std::shared_ptr<superccd::SceneImage> &sceneOut,
                                        QString &error)
{
    if (!ensure6MPCache(inputPath, m_cfaPreviewCache, error)) {
        return false;
    }
    const CfaPreviewCache &cache = m_cfaPreviewCache;
    const SuperCCDMetadata &metadata = cache.metadata;

    std::vector<float> merged;
    const superccd::SrMergeStats mergeStats = mergeCached(settings, merged);

    auto scene = std::make_shared<superccd::SceneImage>();
    scene->iso = metadata.iso > 0 ? metadata.iso : 100.0;
    scene->headroomEv = std::log2(std::max(mergeStats.maxValue, 1.0));
    scene->hasColorMatrix = metadata.hasColorMatrix1;
    scene->xyzToCam = metadata.colorMatrix1;
    if (metadata.hasAsShotNeutral) {
        for (size_t channel = 0; channel < 3; ++channel) {
            scene->asShotMul[channel] = metadata.asShotNeutral[1] / metadata.asShotNeutral[channel];
        }
    }

    // Noise model measured on S3 Pro and S5 Pro frames, in ADU, then normalized.
    // R values are in S units, which multiplies their noise by the gain, and the
    // projection onto S sites averages it down by about a quarter.
    const double white = cache.nominalWhite;
    const double isoScale = scene->iso / 100.0;
    const double gain = cache.calibration.gain[1];
    scene->noise.sRead = static_cast<float>(9.0 * std::pow(isoScale, 0.55) / white);
    scene->noise.sShot = static_cast<float>(0.9 * isoScale / white);
    scene->noise.rRead = static_cast<float>(0.75 * gain * 7.0 * std::pow(isoScale, 0.7) / white);
    scene->noise.rShot = static_cast<float>(0.56 * gain * 2.0 * isoScale / white);
    scene->noise.rStart = static_cast<float>(
        settings.rTransitionStart * cache.calibration.sClip[1] / white);

    if (settings.previewMethod == PreviewMethod::AmazeDebayer) {
        // AMaZE runs inside LibRaw on 16-bit data, scaled the same way as a DNG.
        const double outputRange = std::max(mergeStats.maxValue, 1.0);
        std::vector<uint16_t> merged16;
        quantizeMerged(merged, outputRange, merged16);
        merged = std::vector<float>();

        SuperCCDMetadata amazeMetadata = metadata;
        amazeMetadata.whiteLevel = 65535;
        std::vector<uint16_t> demosaiced;
        int demosaicedWidth = 0;
        int demosaicedHeight = 0;
        if (!demosaicSparseBayerAmaze(merged16, cache.width, cache.height, amazeMetadata,
                                      demosaiced, demosaicedWidth, demosaicedHeight, error)) {
            return false;
        }
        if (!rectifyDemosaicedRgb(demosaiced, demosaicedWidth, demosaicedHeight, metadata,
                                  static_cast<float>(outputRange / 65535.0), *scene, error)) {
            return false;
        }
    } else {
        int rectWidth = 0;
        int rectHeight = 0;
        if (!demosaicToRectified(merged, cache.width, cache.height, metadata, white,
                                 scene->asShotMul, scene->rgb, rectWidth, rectHeight, error)) {
            return false;
        }
        merged = std::vector<float>();
        scene->width = rectWidth;
        scene->height = rectHeight;

        suppressFalseColor(scene->rgb, rectWidth, rectHeight);

        const float inverse[3] = {
            static_cast<float>(1.0 / scene->asShotMul[0]),
            static_cast<float>(1.0 / scene->asShotMul[1]),
            static_cast<float>(1.0 / scene->asShotMul[2])};
        superccd::parallel::forRows(rectHeight, 16, [&](int y, unsigned) {
            float *row = scene->rgb.data() +
                static_cast<size_t>(y) * static_cast<size_t>(rectWidth) * 3;
            for (int x = 0; x < rectWidth; ++x) {
                row[x * 3 + 0] *= inverse[0];
                row[x * 3 + 1] *= inverse[1];
                row[x * 3 + 2] *= inverse[2];
            }
        });
    }

    // Levels where each camera channel stops recording, for the highlight
    // reconstruction in the renderer.
    for (size_t color = 0; color < 3; ++color) {
        scene->channelCeiling[color] = static_cast<float>(
            (cache.calibration.rClip[color] * cache.calibration.gain[color] +
             cache.calibration.intercept[color]) / white);
        scene->recordedCeiling[color] = scene->channelCeiling[color];
    }

    logProcessing("renderScene: %dx%d headroom=%.2f EV blended=%zu replaced=%zu",
                  scene->width, scene->height, scene->headroomEv,
                  mergeStats.blendedSites, mergeStats.replacedSites);
    sceneOut = std::move(scene);
    return true;
}

namespace {
superccd::f200exr::DevelopOptions f200DevelopOptions(const ConversionSettings &settings)
{
    superccd::f200exr::DevelopOptions options;
    options.useBothSets = settings.f200UseBothSets;
    options.jointDemosaic = settings.f200JointDemosaic;
    options.transitionStart = settings.rTransitionStart;
    options.transitionWidth = settings.rTransitionDelay;
    options.transitionSmoothness = settings.rTransitionSmoothness;
    options.removeDefects = settings.removeDefects;
    return options;
}

// The develop options of a capture, with the saved defect map of its camera.
superccd::f200exr::DevelopOptions f200DevelopOptions(const ConversionSettings &settings,
                                                     const superccd::f200exr::Capture &capture)
{
    superccd::f200exr::DevelopOptions options = f200DevelopOptions(settings);
    if (settings.removeDefects) {
        options.knownDefects = superccd::f200exr::loadDefectMap(superccd::f200exr::defectMapKey(capture));
    }
    return options;
}
} // namespace

bool SuperCCDProcessor::isF200ExrRaw(const QString &inputPath)
{
    return superccd::f200exr::isRawDump(inputPath) || superccd::f200exr::isS200ExrRaf(inputPath);
}

bool SuperCCDProcessor::isF200ExrDump(const QString &inputPath)
{
    return superccd::f200exr::isRawDump(inputPath);
}

bool SuperCCDProcessor::ensureF200Capture(const QString &inputPath, QString &error)
{
    const QFileInfo fileInfo(inputPath);
    if (!fileInfo.exists()) {
        error = QStringLiteral("Input file does not exist.");
        return false;
    }
    if (m_f200Capture && m_f200Capture->valid &&
        m_f200Capture->inputPath == inputPath &&
        m_f200Capture->lastModifiedUtc == fileInfo.lastModified().toUTC() &&
        m_f200Capture->fileSize == fileInfo.size()) {
        return true;
    }

    auto capture = std::make_shared<superccd::f200exr::Capture>();
    if (!superccd::f200exr::loadCapture(inputPath, *capture, error)) {
        return false;
    }
    logProcessing("F200EXR capture: %s jpeg=%s black=[%.1f %.1f %.1f %.1f] noise=%.1f "
                  "neutral=[%.4f 1 %.4f] (%s, %d blocks) baseline=%+.2f EV (%s) DR=%d",
                  inputPath.toUtf8().constData(),
                  capture->jpegPath.isEmpty() ? "none" : capture->jpegPath.toUtf8().constData(),
                  capture->black[0], capture->black[1], capture->black[2], capture->black[3],
                  capture->blackNoise,
                  capture->neutral[0], capture->neutral[2],
                  capture->neutralFromJpeg ? "from JPEG" : "default",
                  capture->matchedBlocks,
                  capture->baselineEv,
                  capture->baselineFromJpeg ? "from JPEG" : "from DR setting",
                  superccd::f200exr::dynamicRangePercent(capture->jpeg));
    if (capture->hasMain) {
        logProcessing("F200EXR main set: %s black=[%.1f %.1f %.1f %.1f] gain R=%.4f G=%.4f B=%.4f",
                      capture->mainPath.toUtf8().constData(),
                      capture->mainBlack[0], capture->mainBlack[1], capture->mainBlack[2],
                      capture->mainBlack[3], capture->mainGain[0], capture->mainGain[1],
                      capture->mainGain[2]);
    }
    m_f200Capture = std::move(capture);
    return true;
}

bool SuperCCDProcessor::renderF200BaseScene(const QString &inputPath,
                                            const ConversionSettings &settings,
                                            std::shared_ptr<superccd::SceneImage> &sceneOut,
                                            QString &error)
{
    using namespace superccd::f200exr;
    QElapsedTimer totalClock;
    totalClock.start();
    if (!ensureF200Capture(inputPath, error)) {
        return false;
    }
    const Capture &capture = *m_f200Capture;
    const SuperCCDMetadata &metadata = capture.metadata;

    DevelopResult developed;
    if (!developCapture(capture, f200DevelopOptions(settings, capture), developed, error)) {
        return false;
    }

    // The camera JPEG fixes the exposure: 1.0 is raw white times the baseline,
    // which puts the raw at the brightness the camera rendered (DR200 and DR400
    // shots are underexposed in the raw by design).
    const double gain = std::exp2(capture.baselineEv);
    auto scene = std::make_shared<superccd::SceneImage>();
    scene->width = developed.width;
    scene->height = developed.height;
    scene->rgb = std::move(developed.rgb);
    const float scale = static_cast<float>(gain);
    for (float &value : scene->rgb) {
        value *= scale;
    }

    scene->iso = metadata.iso > 0 ? metadata.iso : 100.0;
    scene->headroomEv = std::max(0.0, std::log2(developed.peak * gain));
    scene->hasColorMatrix = metadata.hasColorMatrix1;
    scene->xyzToCam = metadata.colorMatrix1;
    for (size_t channel = 0; channel < 3; ++channel) {
        scene->asShotMul[channel] = metadata.asShotNeutral[1] / metadata.asShotNeutral[channel];
        scene->channelCeiling[channel] = static_cast<float>(developed.ceiling[channel] * gain);
        scene->recordedCeiling[channel] = static_cast<float>(developed.recorded[channel] * gain);
    }

    // Noise: read noise from the masked columns; shot noise for a small-pixel
    // CCD of roughly 0.5 e-/ADU at ISO 100. In EXR DR the highlights come from
    // the shorter .AM exposure, scaled up by 1 / gain, which multiplies its read
    // noise by that factor and its shot noise variance by the same.
    const double range = kWhiteLevel -
        (capture.black[0] + capture.black[1] + capture.black[2] + capture.black[3]) * 0.25;
    const double isoScale = scene->iso / 100.0;
    scene->noise.sRead = static_cast<float>(capture.blackNoise / range * gain);
    scene->noise.sShot = static_cast<float>(2.0 * isoScale / range * gain);
    if (developed.mode == MergeMode::DynamicRange) {
        const double inverse = 1.0 / capture.mainGain[1];
        scene->noise.rRead = static_cast<float>(capture.mainBlackNoise / range * inverse * gain);
        scene->noise.rShot = static_cast<float>(2.0 * isoScale / range * inverse * gain);
        scene->noise.rStart = static_cast<float>(settings.rTransitionStart * gain);
    } else {
        scene->noise.rStart = 1.0e9f;
    }

    logProcessing("renderF200Scene: %s, %dx%d baseline=%+.2f EV peak=%.2f (%.2f EV over white) "
                  "blended=%zu replaced=%zu EXR mode=0x%x, %lld ms",
                  mergeModeName(developed.mode), scene->width, scene->height, capture.baselineEv,
                  developed.peak, std::log2(developed.peak), developed.blendedSites,
                  developed.replacedSites, capture.jpeg.exrMode,
                  static_cast<long long>(totalClock.elapsed()));
    sceneOut = std::move(scene);
    return true;
}

bool SuperCCDProcessor::markSensorDefect(const QString &inputPath,
                                         const ConversionSettings &settings,
                                         double x,
                                         double y,
                                         QString &message)
{
    using namespace superccd::f200exr;
    if (!isF200ExrRaw(inputPath)) {
        message = QStringLiteral("Dead pixels can only be marked on FinePix F200EXR files.");
        return false;
    }
    if (!m_baseScene.scene || m_baseScene.path != inputPath || !ensureF200Capture(inputPath, message)) {
        if (message.isEmpty()) {
            message = QStringLiteral("Render the preview first.");
        }
        return false;
    }
    // Back to the develop's own grid (before rotation).
    const int width = m_baseScene.scene->width;
    const int height = m_baseScene.scene->height;
    const int turns = ((settings.previewRotation / 90) % 4 + 4) % 4;
    double u = x;
    double v = y;
    if (turns == 1) {
        u = y;
        v = height - 1 - x;
    } else if (turns == 2) {
        u = width - 1 - x;
        v = height - 1 - y;
    } else if (turns == 3) {
        u = width - 1 - y;
        v = x;
    }
    // The two-set merge is sqrt(2) larger than the CFA; one set and EXR DR are on it.
    const double scale = width > kCfaWidth + 8 ? 1.41421356237309515 : 1.0;
    Photosite found;
    if (!findDefectNear(*m_f200Capture, v / scale, u / scale, found)) {
        message = QStringLiteral("No photosite stands out there. Zoom in and click right on the dot.");
        return false;
    }
    const QString key = defectMapKey(*m_f200Capture);
    std::vector<Photosite> map = loadDefectMap(key);
    if (std::find(map.begin(), map.end(), found) != map.end()) {
        message = QStringLiteral("That photosite is already in the map of %1.").arg(key);
        return false;
    }
    map.push_back(found);
    if (!saveDefectMap(key, map)) {
        message = QStringLiteral("Could not save the dead pixel map of %1.").arg(key);
        return false;
    }
    ++m_defectMapRevision;
    message = QStringLiteral("Marked photosite %1/%2 of the %3 set for %4 (%5 in its map).")
                  .arg(found.row)
                  .arg(found.col)
                  .arg(found.set == 0 ? QStringLiteral(".RAW") : QStringLiteral(".AM"))
                  .arg(key)
                  .arg(map.size());
    return true;
}

bool SuperCCDProcessor::learnSensorDefects(const QStringList &paths, QString &message)
{
    using namespace superccd::f200exr;
    struct Camera {
        std::vector<std::vector<Photosite>> shots[2]; // Per pixel set: the shots that have it
    };
    std::map<QString, Camera> cameras;
    for (const QString &path : paths) {
        if (!isF200ExrRaw(path)) {
            continue;
        }
        Capture capture;
        QString error;
        if (!loadCapture(path, capture, error)) {
            continue;
        }
        Camera &camera = cameras[defectMapKey(capture)];
        const std::vector<Photosite> found = detectCaptureDefects(capture);
        for (int set = 0; set < (capture.hasMain ? 2 : 1); ++set) {
            std::vector<Photosite> ofSet;
            std::copy_if(found.begin(), found.end(), std::back_inserter(ofSet),
                         [set](const Photosite &p) { return p.set == set; });
            camera.shots[set].push_back(std::move(ofSet));
        }
    }
    if (cameras.empty()) {
        message = QStringLiteral("No FinePix F200EXR files to learn from.");
        return false;
    }
    QStringList report;
    bool changed = false;
    for (const auto &[key, camera] : cameras) {
        const int shots = static_cast<int>(camera.shots[0].size());
        if (shots < 3) {
            report << QStringLiteral("%1: %2 shot(s), at least 3 needed").arg(key).arg(shots);
            continue;
        }
        std::vector<Photosite> map = loadDefectMap(key);
        int added = 0;
        for (int set = 0; set < 2; ++set) {
            const int count = static_cast<int>(camera.shots[set].size());
            if (count < 3) {
                continue;
            }
            for (const Photosite &p : recurringDefects(camera.shots[set], std::max(3, (count + 4) / 5))) {
                if (std::find(map.begin(), map.end(), p) == map.end()) {
                    map.push_back(p);
                    ++added;
                }
            }
        }
        if (added > 0) {
            if (!saveDefectMap(key, map)) {
                report << QStringLiteral("%1: could not save the map").arg(key);
                continue;
            }
            changed = true;
        }
        report << QStringLiteral("%1: %2 new from %3 shots, %4 in the map").arg(key).arg(added).arg(shots).arg(map.size());
    }
    if (changed) {
        ++m_defectMapRevision;
    }
    message = report.join(QStringLiteral("; "));
    return changed;
}

bool SuperCCDProcessor::clearSensorDefects(const QString &inputPath, QString &message)
{
    using namespace superccd::f200exr;
    if (!isF200ExrRaw(inputPath) || !ensureF200Capture(inputPath, message)) {
        if (message.isEmpty()) {
            message = QStringLiteral("Not a FinePix F200EXR file.");
        }
        return false;
    }
    const QString key = defectMapKey(*m_f200Capture);
    if (!saveDefectMap(key, {})) {
        message = QStringLiteral("Could not remove the dead pixel map of %1.").arg(key);
        return false;
    }
    ++m_defectMapRevision;
    message = QStringLiteral("Dead pixel map of %1 cleared.").arg(key);
    return true;
}

SuperCCDProcessor::ControlRelevance SuperCCDProcessor::controlRelevance(const QString &inputPath,
                                                                         const ConversionSettings &settings)
{
    ControlRelevance relevance;
    if (!isF200ExrRaw(inputPath)) {
        return relevance;
    }
    relevance.rNoiseReduction = false;
    relevance.previewMethod = false;
    relevance.planeExport = false;
    relevance.sensorDefects = true;
    relevance.highlightReconstruction = false;
    QString error;
    // Only EXR DR merges two exposures; one set, the 12 MP merge and EXR SN have
    // no transition.
    relevance.transition = ensureF200Capture(inputPath, error) &&
        superccd::f200exr::chooseMergeMode(*m_f200Capture, settings.f200UseBothSets) ==
            superccd::f200exr::MergeMode::DynamicRange;
    return relevance;
}

int SuperCCDProcessor::sensorDefectCount(const QString &inputPath)
{
    using namespace superccd::f200exr;
    QString error;
    if (!isF200ExrRaw(inputPath) || !ensureF200Capture(inputPath, error)) {
        return -1;
    }
    return static_cast<int>(loadDefectMap(defectMapKey(*m_f200Capture)).size());
}

bool SuperCCDProcessor::processF200(const QString &inputPath,
                                    const QString &outputPath,
                                    const ConversionSettings &settings,
                                    QString &error)
{
    using namespace superccd::f200exr;
    if (!ensureF200Capture(inputPath, error)) {
        return false;
    }
    const Capture &capture = *m_f200Capture;
    const DevelopOptions options = f200DevelopOptions(settings, capture);
    if (chooseMergeMode(capture, options.useBothSets) == MergeMode::DynamicRange) {
        // EXR DR: the highlight-merged CFA, scaled into 16 bits like the S3 S+R
        // DNG. BaselineExposure puts .RAW white back where the camera had it.
        std::vector<float> merged;
        DevelopResult stats;
        mergeDynamicRangeCfa(capture, options, merged, stats);
        const double outputRange = std::max(stats.peak, 1.0);
        std::vector<uint16_t> codes;
        quantizeMerged(merged, outputRange, codes);
        SuperCCDMetadata metadata = capture.metadata;
        metadata.blackLevels = {0.0, 0.0, 0.0, 0.0};
        metadata.whiteLevel = 65535;
        metadata.baselineExposure = capture.baselineEv + std::log2(outputRange);
        metadata.hasBaselineExposure = true;
        logProcessing("F200EXR DR DNG: peak=%.3f (%.2f EV over .RAW white) blended=%zu replaced=%zu",
                      stats.peak, std::log2(outputRange), stats.blendedSites, stats.replacedSites);
        return DngWriter::writeDng(outputPath, codes, kCfaWidth, kCfaHeight, 16, metadata, error);
    }
    // A plain Bayer DNG of the .RAW set. A CFA DNG cannot describe the
    // 45-degree two-set lattice; the 12 MP merge goes out as a preview export.
    // The S200EXR matrix gives Fuji colour, and BaselineExposure opens it at the
    // brightness of the camera JPEG.
    std::vector<uint16_t> cfa;
    extractCfa(capture, cfa);
    return DngWriter::writeDng(outputPath, cfa, kCfaWidth, kCfaHeight, 16,
                               capture.metadata, error);
}

bool SuperCCDProcessor::exportRaf(const QString &inputPath,
                                  const QString &outputPath,
                                  QString &error)
{
    if (!isF200ExrRaw(inputPath)) {
        error = QStringLiteral("RAF export is only available for F200EXR RAW files.");
        return false;
    }
    if (!ensureF200Capture(inputPath, error)) {
        return false;
    }
    return superccd::f200exr::writeRaf(*m_f200Capture, outputPath, error);
}

bool SuperCCDProcessor::ensure6MPCache(const QString &inputPath,
                                       CfaPreviewCache &cache,
                                       QString &error)
{
    const QFileInfo fileInfo(inputPath);
    if (!fileInfo.exists()) {
        error = QStringLiteral("Input file does not exist.");
        return false;
    }

    const QDateTime lastModifiedUtc = fileInfo.lastModified().toUTC();
    const qint64 fileSize = fileInfo.size();
    if (cache.valid &&
        cache.inputPath == inputPath &&
        cache.lastModifiedUtc == lastModifiedUtc &&
        cache.fileSize == fileSize) {
        return true;
    }

    CfaPreviewCache rebuilt;
    rebuilt.inputPath = inputPath;
    rebuilt.lastModifiedUtc = lastModifiedUtc;
    rebuilt.fileSize = fileSize;

    int rWidth = 0;
    int rHeight = 0;
    int rBitDepth = 0;
    SuperCCDMetadata rMetadata;
    QString sError;
    QString rError;
    std::future<bool> sRead = std::async(
        std::launch::async,
        [&]() {
            return readSelectedShotCfa(inputPath,
                                       0,
                                       false,
                                       rebuilt.sCfa,
                                       rebuilt.width,
                                       rebuilt.height,
                                       rebuilt.bitDepth,
                                       rebuilt.metadata,
                                       &rebuilt.sChannels,
                                       sError);
        });
    const bool rRead = readSelectedShotCfa(inputPath,
                                          1,
                                          false,
                                          rebuilt.rCfa,
                                          rWidth,
                                          rHeight,
                                          rBitDepth,
                                          rMetadata,
                                          &rebuilt.rChannels,
                                          rError);
    const bool sReadSucceeded = sRead.get();
    if (!sReadSucceeded) {
        error = sError;
        return false;
    }
    if (!rRead) {
        error = rError;
        return false;
    }
    if (rebuilt.bitDepth != rBitDepth) {
        error = QStringLiteral("S and R bit depths do not match.");
        return false;
    }

    std::vector<uint16_t> alignedRCfa;
    std::vector<uint8_t> canonicalChannels;
    superccd::CfaPlaneAlignmentInfo alignmentInfo;
    std::string alignmentError;
    if (!superccd::alignSecondaryCfaToPrimary(
            rebuilt.sCfa,
            rebuilt.sChannels,
            rebuilt.width,
            rebuilt.height,
            rebuilt.metadata.fujiWidth,
            rebuilt.rCfa,
            rebuilt.rChannels,
            rWidth,
            rHeight,
            rMetadata.fujiWidth,
            alignedRCfa,
            canonicalChannels,
            alignmentInfo,
            alignmentError)) {
        error = QStringLiteral(
                    "Unable to align S and R canvases without changing the CFA: %1")
                    .arg(QString::fromStdString(alignmentError));
        return false;
    }

    logProcessing(
        "S/R CFA alignment: S=%dx%d fujiWidth=%d R=%dx%d fujiWidth=%d "
        "offset=(%d,%d) metadata=%d colorMatch=%.6f corr=%.6f "
        "extrapolated=%zu dropped=%zu",
        rebuilt.width,
        rebuilt.height,
        rebuilt.metadata.fujiWidth,
        rWidth,
        rHeight,
        rMetadata.fujiWidth,
        alignmentInfo.offsetX,
        alignmentInfo.offsetY,
        alignmentInfo.usedMetadataOffset ? 1 : 0,
        alignmentInfo.colorMatchRatio,
        alignmentInfo.correlation,
        alignmentInfo.extrapolatedSamples,
        alignmentInfo.droppedSourceSamples);

    rebuilt.rCfa = std::move(alignedRCfa);
    rebuilt.channels = std::move(canonicalChannels);
    rebuilt.sChannels.clear();
    rebuilt.rChannels.clear();

    rebuilt.nominalWhite = std::max<double>(rebuilt.metadata.whiteLevel, 1.0);
    superccd::projectRToSSites(rebuilt.rCfa, rebuilt.channels, rebuilt.width, rebuilt.height,
                               rebuilt.projectedR);
    rebuilt.calibration = superccd::calibrateSr(rebuilt.sCfa,
                                                rebuilt.projectedR,
                                                rebuilt.channels,
                                                rebuilt.width,
                                                rebuilt.height,
                                                rebuilt.nominalWhite,
                                                rebuilt.metadata.iso);
    logProcessing(
        "S/R calibration: gain R=%.3f G=%.3f B=%.3f intercept=%.1f/%.1f/%.1f "
        "sClip=%.0f/%.0f/%.0f rClip=%.0f/%.0f/%.0f blocks=%d/%d/%d",
        rebuilt.calibration.gain[0], rebuilt.calibration.gain[1], rebuilt.calibration.gain[2],
        rebuilt.calibration.intercept[0], rebuilt.calibration.intercept[1],
        rebuilt.calibration.intercept[2],
        rebuilt.calibration.sClip[0], rebuilt.calibration.sClip[1], rebuilt.calibration.sClip[2],
        rebuilt.calibration.rClip[0], rebuilt.calibration.rClip[1], rebuilt.calibration.rClip[2],
        rebuilt.calibration.fittedBlocks[0], rebuilt.calibration.fittedBlocks[1],
        rebuilt.calibration.fittedBlocks[2]);

    QImage embeddedThumb;
    if (extractEmbeddedThumbnail(inputPath, embeddedThumb, nullptr)) {
        rebuilt.metadata.embeddedThumbnail = embeddedThumb;
    }

    rebuilt.valid = true;
    cache = std::move(rebuilt);
    return true;
}

bool SuperCCDProcessor::readSelectedShotCfa(const QString &inputPath,
                                            int shotSelect,
                                            bool output12MP,
                                            std::vector<uint16_t> &cfaData,
                                            int &width,
                                            int &height,
                                            int &bitDepth,
                                            SuperCCDMetadata &metadata,
                                            std::vector<uint8_t> *channelMap,
                                            QString &error)
{
    logProcessing("readSelectedShotCfa open_file: %s shot=%d",
                  inputPath.toUtf8().constData(),
                  shotSelect);

    // This reader runs concurrently for the S and R shots. A stack-allocated
    // LibRaw exceeds the default macOS worker-thread stack.
    auto rawStorage = std::make_unique<LibRaw>();
    LibRaw &raw = *rawStorage;
    raw.imgdata.rawparams.shot_select = static_cast<unsigned>(shotSelect);

    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    logProcessing("readSelectedShotCfa identified: shot=%d raw_count=%u width=%u height=%u maximum=%u",
                  shotSelect,
                  raw.imgdata.idata.raw_count,
                  raw.imgdata.sizes.width,
                  raw.imgdata.sizes.height,
                  raw.imgdata.color.maximum);

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    metadata.fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm localTime {};
#ifdef _WIN32
        localtime_s(&localTime, &raw.imgdata.other.timestamp);
#else
        localtime_r(&raw.imgdata.other.timestamp, &localTime);
#endif
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", &localTime);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    populateBasicMetadata(raw, metadata);

    if (raw.imgdata.rawdata.raw_image == nullptr) {
        error = QStringLiteral("Unable to access native raw image buffer.");
        return false;
    }

    metadata.whiteLevel = static_cast<uint16_t>(std::min<unsigned>(raw.imgdata.color.maximum, 65535u));

    const auto &color = raw.imgdata.color;
    const auto &dngLevels = raw.imgdata.color.dng_levels;
    const double blackR = dngLevels.dng_black ? static_cast<double>(dngLevels.dng_black)
                                              : static_cast<double>(color.cblack[0] ? color.cblack[0] : color.black);
    const double blackG2 = dngLevels.dng_black ? static_cast<double>(dngLevels.dng_black)
                                               : static_cast<double>(color.cblack[1] ? color.cblack[1] : color.black);
    const double blackB = dngLevels.dng_black ? static_cast<double>(dngLevels.dng_black)
                                              : static_cast<double>(color.cblack[2] ? color.cblack[2] : color.black);
    const double blackG1 = dngLevels.dng_black ? static_cast<double>(dngLevels.dng_black)
                                               : static_cast<double>(color.cblack[3] ? color.cblack[3] : color.black);
    metadata.blackLevels = {blackG1, blackB, blackR, blackG2};
    metadata.hasBlackLevels = (blackG1 > 0.0 || blackB > 0.0 || blackR > 0.0 || blackG2 > 0.0);

    double neutralR = 0.0;
    double neutralG = 0.0;
    double neutralB = 0.0;
    if (color.cam_mul[0] > 0.0f && color.cam_mul[1] > 0.0f && color.cam_mul[2] > 0.0f) {
        neutralR = 1.0 / static_cast<double>(color.cam_mul[0]);
        const double neutralG1 = 1.0 / static_cast<double>(color.cam_mul[1]);
        neutralB = 1.0 / static_cast<double>(color.cam_mul[2]);
        const double g2Mul = color.cam_mul[3] > 0.0f ? color.cam_mul[3] : color.cam_mul[1];
        const double neutralG2 = 1.0 / static_cast<double>(g2Mul);
        neutralG = 0.5 * (neutralG1 + neutralG2);
    }
    if (neutralR > 0.0 && neutralG > 0.0 && neutralB > 0.0) {
        const double scale = 1.0 / neutralG;
        metadata.asShotNeutral = {neutralR * scale, 1.0, neutralB * scale};
        metadata.hasAsShotNeutral = true;
        // Compute tint from G1 vs G2 difference: positive = green cast, negative = magenta cast
        const double neutralG1 = 1.0 / static_cast<double>(color.cam_mul[1]);
        const double g2Mul = color.cam_mul[3] > 0.0f ? color.cam_mul[3] : color.cam_mul[1];
        const double neutralG2 = 1.0 / static_cast<double>(g2Mul);
        metadata.asShotTint = (neutralG2 > 0.0) ? ((neutralG1 - neutralG2) / neutralG2) * 100.0 : 0.0;
        logProcessing("AsShotNeutral extracted: cam_mul[0]=%.4f [1]=%.4f [2]=%.4f [3]=%.4f -> neutral R=%.4f G=%.4f B=%.4f -> asShotNeutral={%.4f, 1.0, %.4f} tint=%.2f",
                      color.cam_mul[0], color.cam_mul[1], color.cam_mul[2], color.cam_mul[3],
                      neutralR, neutralG, neutralB,
                      metadata.asShotNeutral[0], metadata.asShotNeutral[2],
                      metadata.asShotTint);
    }

    bool hasColorMatrix = false;
    std::array<double, 9> collapsedColorMatrix = {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
    const bool haveDngColor = raw.imgdata.color.dng_color[0].parsedfields != 0;
    if (haveDngColor) {
        for (int xyz = 0; xyz < 3; ++xyz) {
            collapsedColorMatrix[xyz + 0] = static_cast<double>(raw.imgdata.color.dng_color[0].colormatrix[0][xyz]);
            collapsedColorMatrix[xyz + 3] = 0.5 * (
                static_cast<double>(raw.imgdata.color.dng_color[0].colormatrix[1][xyz]) +
                static_cast<double>(raw.imgdata.color.dng_color[0].colormatrix[3][xyz]));
            collapsedColorMatrix[xyz + 6] = static_cast<double>(raw.imgdata.color.dng_color[0].colormatrix[2][xyz]);
        }
        hasColorMatrix = true;
    } else {
        bool anyCamXyz = false;
        for (int row = 0; row < 4; ++row) {
            for (int xyz = 0; xyz < 3; ++xyz) {
                if (std::abs(static_cast<double>(color.cam_xyz[row][xyz])) > 1e-6) {
                    anyCamXyz = true;
                    break;
                }
            }
            if (anyCamXyz) {
                break;
            }
        }
        if (anyCamXyz) {
            for (int xyz = 0; xyz < 3; ++xyz) {
                collapsedColorMatrix[xyz + 0] = static_cast<double>(color.cam_xyz[0][xyz]);
                collapsedColorMatrix[xyz + 3] = 0.5 * (
                    static_cast<double>(color.cam_xyz[1][xyz]) +
                    static_cast<double>(color.cam_xyz[3][xyz]));
                collapsedColorMatrix[xyz + 6] = static_cast<double>(color.cam_xyz[2][xyz]);
            }
            hasColorMatrix = true;
        }
    }
    metadata.colorMatrix1 = collapsedColorMatrix;
    metadata.hasColorMatrix1 = hasColorMatrix;

    // Extract FujiCurve tone curve (65536 entries of 16-bit values)
    bool hasCurveData = false;
    metadata.curve.resize(65536);
    for (int i = 0; i < 65536; ++i) {
        if (raw.imgdata.color.curve[i] != i) {  // curve is initialized to identity
            metadata.curve.data()[i] = raw.imgdata.color.curve[i];
            hasCurveData = true;
        } else {
            metadata.curve.data()[i] = static_cast<unsigned short>(i);
        }
    }
    metadata.hasCurve = hasCurveData;
    if (hasCurveData) {
        logProcessing("FujiCurve extracted: curve identity=%s", hasCurveData ? "no" : "yes");
    }

    logProcessing("selected shot metadata: shot=%d white=%u black=[%.2f %.2f %.2f %.2f] neutral=[%.5f %.5f %.5f] colorMatrix=%d curve=%d",
                  shotSelect,
                  metadata.whiteLevel,
                  metadata.blackLevels[0],
                  metadata.blackLevels[1],
                  metadata.blackLevels[2],
                  metadata.blackLevels[3],
                  metadata.asShotNeutral[0],
                  metadata.asShotNeutral[1],
                  metadata.asShotNeutral[2],
                  metadata.hasColorMatrix1 ? 1 : 0,
                  metadata.hasCurve ? 1 : 0);

    result = raw.raw2image();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.image == nullptr) {
        error = QStringLiteral("Unable to access Fuji-rotated image buffer.");
        return false;
    }

    bitDepth = 16;

    if (!output12MP) {
        width = raw.imgdata.sizes.iwidth;
        height = raw.imgdata.sizes.iheight;
        if (width <= 0 || height <= 0) {
            error = QStringLiteral("Invalid rotated image dimensions for selected shot.");
            return false;
        }

        cfaData.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
        if (channelMap) {
            channelMap->assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0xFF);
        }

        uint16_t minValue = 65535;
        uint16_t maxValue = 0;
        uint64_t nonZero = 0;
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        for (size_t i = 0; i < pixelCount; ++i) {
            uint16_t value = 0;
            for (int c = 0; c < 4; ++c) {
                const uint16_t sample = raw.imgdata.image[i][c];
                if (sample != 0) {
                    value = sample;
                    if (channelMap) {
                        (*channelMap)[i] = static_cast<uint8_t>(c);
                    }
                    break;
                }
            }

            if (value != 0) {
                nonZero++;
                if (value < minValue) minValue = value;
                if (value > maxValue) maxValue = value;
            }
            cfaData[i] = value;
        }

        logProcessing("readSelectedShotCfa completed: shot=%d mode=6MP width=%d height=%d nonZero=%llu range=%u..%u",
                      shotSelect,
                      width,
                      height,
                      static_cast<unsigned long long>(nonZero),
                      minValue,
                      maxValue);
        return true;
    }

    const int activeW = raw.imgdata.sizes.width;
    const int activeH = raw.imgdata.sizes.height;
    const int analysisWidth = activeW - (activeW % 2);
    const int analysisHeight = activeH - (activeH % 2);
    const int fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;
    int minDiagX = INT_MAX;
    int minDiagY = INT_MAX;
    int maxDiagX = -1;
    int maxDiagY = -1;

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(activeW) + static_cast<size_t>(x);
            for (int c = 0; c < 4; ++c) {
                if (raw.imgdata.image[srcIdx][c] == 0) {
                    continue;
                }
                const int diagX = (x + y) >> 1;
                const int diagY = ((y - x) >> 1) + fujiWidth;
                if (diagX < minDiagX) minDiagX = diagX;
                if (diagY < minDiagY) minDiagY = diagY;
                if (diagX > maxDiagX) maxDiagX = diagX;
                if (diagY > maxDiagY) maxDiagY = diagY;
            }
        }
    }

    if (minDiagX > maxDiagX || minDiagY > maxDiagY) {
        error = QStringLiteral("Unable to derive 12MP SuperCCD bounds.");
        return false;
    }

    const int diagWidth = maxDiagX - minDiagX + 1;
    const int diagHeight = maxDiagY - minDiagY + 1;
    const int planeWidth = ((diagWidth + 1) / 2) * 2;
    const int compactPlaneWidth = planeWidth / 2;
    std::vector<uint16_t> compactG1(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactR(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactB(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint16_t> compactG2(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskG1(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskR(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskB(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    std::vector<uint8_t> maskG2(static_cast<size_t>(compactPlaneWidth) * static_cast<size_t>(diagHeight));
    uint64_t packed = 0;
    uint64_t collisions = 0;
    uint64_t paritySkips = 0;

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(activeW) + static_cast<size_t>(x);
            const int diagX = ((x + y) >> 1) - minDiagX;
            const int diagY = (((y - x) >> 1) + fujiWidth) - minDiagY;
            if (diagX < 0 || diagX >= diagWidth || diagY < 0 || diagY >= diagHeight) {
                continue;
            }

            for (int c = 0; c < 4; ++c) {
                const uint16_t sample = raw.imgdata.image[srcIdx][c];
                if (sample == 0) {
                    continue;
                }

                const int rowParity = diagY & 1;
                std::vector<uint16_t> *plane = nullptr;
                std::vector<uint8_t> *mask = nullptr;
                int phaseBase = 0;
                switch (c) {
                case 3:
                    plane = &compactG1;
                    mask = &maskG1;
                    phaseBase = 1;
                    break;
                case 2:
                    plane = &compactB;
                    mask = &maskB;
                    phaseBase = 0;
                    break;
                case 0:
                    plane = &compactR;
                    mask = &maskR;
                    phaseBase = 1;
                    break;
                case 1:
                    plane = &compactG2;
                    mask = &maskG2;
                    phaseBase = 0;
                    break;
                default:
                    continue;
                }

                const int expectedParity = ((rowParity & 1) == 0) ? phaseBase : (1 - phaseBase);
                if ((diagX & 1) != expectedParity) {
                    paritySkips++;
                    continue;
                }

                const int compactX = (diagX - expectedParity) / 2;
                if (compactX < 0 || compactX >= compactPlaneWidth) {
                    continue;
                }

                const size_t dstIdx = static_cast<size_t>(diagY) * static_cast<size_t>(compactPlaneWidth) +
                                      static_cast<size_t>(compactX);
                if ((*mask)[dstIdx]) {
                    collisions++;
                }
                (*plane)[dstIdx] = sample;
                (*mask)[dstIdx] = 1;
                packed++;
            }
        }
    }

    std::vector<uint16_t> planeG1;
    std::vector<uint16_t> planeR;
    std::vector<uint16_t> planeB;
    std::vector<uint16_t> planeG2;
    expandDiagonalPlane(compactG1, maskG1, compactPlaneWidth, diagHeight, 1, planeG1, planeWidth);
    expandDiagonalPlane(compactR, maskR, compactPlaneWidth, diagHeight, 1, planeR, planeWidth);
    expandDiagonalPlane(compactB, maskB, compactPlaneWidth, diagHeight, 0, planeB, planeWidth);
    expandDiagonalPlane(compactG2, maskG2, compactPlaneWidth, diagHeight, 0, planeG2, planeWidth);

    width = planeWidth * 2;
    height = diagHeight * 2;
    cfaData.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
    if (channelMap) {
        channelMap->assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0xFF);
    }

    uint16_t minValue = 65535;
    uint16_t maxValue = 0;
    for (int py = 0; py < diagHeight; ++py) {
        for (int px = 0; px < planeWidth; ++px) {
            const size_t planeIdx = static_cast<size_t>(py) * static_cast<size_t>(planeWidth) +
                                    static_cast<size_t>(px);
            const size_t row0 = static_cast<size_t>(py * 2) * static_cast<size_t>(width);
            const size_t row1 = static_cast<size_t>(py * 2 + 1) * static_cast<size_t>(width);
            cfaData[row0 + static_cast<size_t>(px * 2)] = planeG1[planeIdx];
            cfaData[row0 + static_cast<size_t>(px * 2 + 1)] = planeB[planeIdx];
            cfaData[row1 + static_cast<size_t>(px * 2)] = planeR[planeIdx];
            cfaData[row1 + static_cast<size_t>(px * 2 + 1)] = planeG2[planeIdx];
            if (channelMap) {
                (*channelMap)[row0 + static_cast<size_t>(px * 2)] = 3;
                (*channelMap)[row0 + static_cast<size_t>(px * 2 + 1)] = 2;
                (*channelMap)[row1 + static_cast<size_t>(px * 2)] = 0;
                (*channelMap)[row1 + static_cast<size_t>(px * 2 + 1)] = 1;
            }
            const uint16_t blockValues[4] = {
                planeG1[planeIdx], planeB[planeIdx], planeR[planeIdx], planeG2[planeIdx]
            };
            for (uint16_t value : blockValues) {
                if (value == 0) {
                    continue;
                }
                if (value < minValue) minValue = value;
                if (value > maxValue) maxValue = value;
            }
        }
    }

    logProcessing("readSelectedShotCfa completed: shot=%d mode=12MP width=%d height=%d packed=%llu collisions=%llu paritySkips=%llu range=%u..%u",
                  shotSelect,
                  width,
                  height,
                  static_cast<unsigned long long>(packed),
                  static_cast<unsigned long long>(collisions),
                  static_cast<unsigned long long>(paritySkips),
                  minValue,
                  maxValue);
    return true;
}

bool SuperCCDProcessor::readNativeRawPartitionRgb(const QString &inputPath,
                                                  int partitionMode,
                                                  int partitionClass,
                                                  std::vector<uint16_t> &rgbData,
                                                  int &width,
                                                  int &height,
                                                  int &bitDepth,
                                                  SuperCCDMetadata &metadata,
                                                  QString &error)
{
    logProcessing("readNativeRawPartitionRgb open_file: %s mode=%d class=%d",
                  inputPath.toUtf8().constData(),
                  partitionMode,
                  partitionClass);

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.rawdata.raw_image == nullptr) {
        error = QStringLiteral("Unable to access native raw image buffer.");
        return false;
    }

    const int rawWidth = raw.imgdata.rawdata.sizes.raw_width;
    const int rawHeight = raw.imgdata.rawdata.sizes.raw_height;
    const int topMargin = raw.imgdata.sizes.top_margin;
    const int leftMargin = raw.imgdata.sizes.left_margin;
    const int visibleWidth = rawWidth - (leftMargin * 2);
    const int visibleHeight = rawHeight - (topMargin * 2);
    if (visibleWidth <= 0 || visibleHeight <= 0) {
        error = QStringLiteral("Invalid visible raw dimensions.");
        return false;
    }

    if (partitionMode == 0 && partitionClass == 0) {
        logNativePairDirectionStats(raw.imgdata.rawdata.raw_image,
                                    rawWidth,
                                    leftMargin,
                                    topMargin,
                                    visibleWidth,
                                    visibleHeight);
        logProcessing("Entering same-color pair stats");
        logNativeSameColorPairDirectionStats(raw,
                                             raw.imgdata.rawdata.raw_image,
                                             rawWidth,
                                             leftMargin,
                                             topMargin,
                                             visibleWidth,
                                             visibleHeight);
        logProcessing("Leaving same-color pair stats");
    }

    std::vector<uint16_t> plane(static_cast<size_t>(visibleWidth) * static_cast<size_t>(visibleHeight));
    std::vector<uint8_t> mask(static_cast<size_t>(visibleWidth) * static_cast<size_t>(visibleHeight));
    uint64_t packed = 0;
    uint64_t nonZero = 0;

    for (int y = 0; y < visibleHeight; ++y) {
        for (int x = 0; x < visibleWidth; ++x) {
            const int rawRow = y + topMargin;
            const int rawCol = x + leftMargin;
            const size_t rawIdx = static_cast<size_t>(rawRow) * static_cast<size_t>(rawWidth) +
                                  static_cast<size_t>(rawCol);
            const uint16_t sample = raw.imgdata.rawdata.raw_image[rawIdx];
            if (sample == 0) {
                continue;
            }
            nonZero++;

            bool selected = false;
            if (partitionMode == 0) {
                selected = ((y & 1) == partitionClass);
            } else {
                selected = (((x + y) & 1) == partitionClass);
            }

            if (!selected) {
                continue;
            }

            const size_t dstIdx = static_cast<size_t>(y) * static_cast<size_t>(visibleWidth) +
                                  static_cast<size_t>(x);
            plane[dstIdx] = sample;
            mask[dstIdx] = 1;
            packed++;
        }
    }

    width = visibleWidth;
    height = visibleHeight;
    bitDepth = 16;
    rgbData.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
        const uint16_t value = plane[i];
        rgbData[i * 3 + 0] = value;
        rgbData[i * 3 + 1] = value;
        rgbData[i * 3 + 2] = value;
    }

    logProcessing("readNativeRawPartitionRgb completed: mode=%d class=%d width=%d height=%d packed=%llu nonZero=%llu",
                  partitionMode,
                  partitionClass,
                  width,
                  height,
                  static_cast<unsigned long long>(packed),
                  static_cast<unsigned long long>(nonZero));
    return true;
}

bool SuperCCDProcessor::readNativeVerticalPairRgb(const QString &inputPath,
                                                  bool brighterSample,
                                                  int columnParity,
                                                  std::vector<uint16_t> &rgbData,
                                                  int &width,
                                                  int &height,
                                                  int &bitDepth,
                                                  SuperCCDMetadata &metadata,
                                                  QString &error)
{
    logProcessing("readNativeVerticalPairRgb open_file: %s brighter=%d columnParity=%d",
                  inputPath.toUtf8().constData(),
                  brighterSample ? 1 : 0,
                  columnParity);

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.rawdata.raw_image == nullptr) {
        error = QStringLiteral("Unable to access native raw image buffer.");
        return false;
    }

    const int rawWidth = raw.imgdata.rawdata.sizes.raw_width;
    const int rawHeight = raw.imgdata.rawdata.sizes.raw_height;
    const int topMargin = raw.imgdata.sizes.top_margin;
    const int leftMargin = raw.imgdata.sizes.left_margin;
    const int visibleWidth = rawWidth - (leftMargin * 2);
    const int visibleHeight = rawHeight - (topMargin * 2);
    if (visibleWidth <= 0 || visibleHeight < 2) {
        error = QStringLiteral("Invalid visible raw dimensions for vertical pairing.");
        return false;
    }

    if (columnParity < 0 || columnParity > 1) {
        error = QStringLiteral("Invalid column parity for vertical pairing.");
        return false;
    }

    width = visibleWidth / 2;
    height = visibleHeight / 2;
    bitDepth = 16;
    std::vector<uint16_t> plane(static_cast<size_t>(width) * static_cast<size_t>(height));
    uint64_t pairCount = 0;

    for (int outY = 0; outY < height; ++outY) {
        const int y0 = outY * 2;
        const int y1 = y0 + 1;
        for (int outX = 0; outX < width; ++outX) {
            const int x = outX * 2 + columnParity;
            const int rawRowA = y0 + topMargin;
            const int rawRowB = y1 + topMargin;
            const int rawCol = x + leftMargin;
            const uint16_t a = raw.imgdata.rawdata.raw_image[static_cast<size_t>(rawRowA) * static_cast<size_t>(rawWidth) +
                                                             static_cast<size_t>(rawCol)];
            const uint16_t b = raw.imgdata.rawdata.raw_image[static_cast<size_t>(rawRowB) * static_cast<size_t>(rawWidth) +
                                                             static_cast<size_t>(rawCol)];
            if (a == 0 || b == 0) {
                continue;
            }

            plane[static_cast<size_t>(outY) * static_cast<size_t>(width) + static_cast<size_t>(outX)] =
                brighterSample ? (a > b ? a : b) : (a < b ? a : b);
            pairCount++;
        }
    }

    rgbData.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
        const uint16_t value = plane[i];
        rgbData[i * 3 + 0] = value;
        rgbData[i * 3 + 1] = value;
        rgbData[i * 3 + 2] = value;
    }

    logProcessing("readNativeVerticalPairRgb completed: brighter=%d columnParity=%d width=%d height=%d pairs=%llu",
                  brighterSample ? 1 : 0,
                  columnParity,
                  width,
                  height,
                  static_cast<unsigned long long>(pairCount));
    return true;
}

bool SuperCCDProcessor::readNativeSameColorPairRgb(const QString &inputPath,
                                                   int dx,
                                                   int dy,
                                                   bool brighterSample,
                                                   std::vector<uint16_t> &rgbData,
                                                   int &width,
                                                   int &height,
                                                   int &bitDepth,
                                                   SuperCCDMetadata &metadata,
                                                   QString &error)
{
    logProcessing("readNativeSameColorPairRgb open_file: %s dx=%d dy=%d brighter=%d",
                  inputPath.toUtf8().constData(),
                  dx,
                  dy,
                  brighterSample ? 1 : 0);

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.rawdata.raw_image == nullptr) {
        error = QStringLiteral("Unable to access native raw image buffer.");
        return false;
    }

    const int rawWidth = raw.imgdata.rawdata.sizes.raw_width;
    const int rawHeight = raw.imgdata.rawdata.sizes.raw_height;
    const int topMargin = raw.imgdata.sizes.top_margin;
    const int leftMargin = raw.imgdata.sizes.left_margin;
    const int visibleWidth = rawWidth - (leftMargin * 2);
    const int visibleHeight = rawHeight - (topMargin * 2);
    const int outWidth = visibleWidth - std::abs(dx);
    const int outHeight = visibleHeight - std::abs(dy);
    if (outWidth <= 0 || outHeight <= 0) {
        error = QStringLiteral("Invalid same-color pair output dimensions.");
        return false;
    }

    width = outWidth;
    height = outHeight;
    bitDepth = 16;
    std::vector<uint16_t> plane(static_cast<size_t>(width) * static_cast<size_t>(height));
    uint64_t pairCount = 0;

    const int startX = dx < 0 ? -dx : 0;
    const int startY = dy < 0 ? -dy : 0;
    for (int outY = 0; outY < outHeight; ++outY) {
        const int y = startY + outY;
        const int ny = y + dy;
        for (int outX = 0; outX < outWidth; ++outX) {
            const int x = startX + outX;
            const int nx = x + dx;

            const int rawRowA = y + topMargin;
            const int rawColA = x + leftMargin;
            const int rawRowB = ny + topMargin;
            const int rawColB = nx + leftMargin;
            const int colorA = raw.COLOR(rawRowA, rawColA);
            const int colorB = raw.COLOR(rawRowB, rawColB);
            if (colorA != colorB) {
                continue;
            }

            const uint16_t a = raw.imgdata.rawdata.raw_image[static_cast<size_t>(rawRowA) * static_cast<size_t>(rawWidth) +
                                                             static_cast<size_t>(rawColA)];
            const uint16_t b = raw.imgdata.rawdata.raw_image[static_cast<size_t>(rawRowB) * static_cast<size_t>(rawWidth) +
                                                             static_cast<size_t>(rawColB)];
            if (a == 0 || b == 0) {
                continue;
            }

            plane[static_cast<size_t>(outY) * static_cast<size_t>(width) + static_cast<size_t>(outX)] =
                brighterSample ? (a > b ? a : b) : (a < b ? a : b);
            pairCount++;
        }
    }

    rgbData.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
        const uint16_t value = plane[i];
        rgbData[i * 3 + 0] = value;
        rgbData[i * 3 + 1] = value;
        rgbData[i * 3 + 2] = value;
    }

    logProcessing("readNativeSameColorPairRgb completed: dx=%d dy=%d brighter=%d width=%d height=%d pairs=%llu",
                  dx,
                  dy,
                  brighterSample ? 1 : 0,
                  width,
                  height,
                  static_cast<unsigned long long>(pairCount));
    return true;
}

bool SuperCCDProcessor::readProcessedRgb(const QString &inputPath,
                                         std::vector<uint16_t> &rgbData,
                                         int &width,
                                         int &height,
                                         int &bitDepth,
                                         SuperCCDMetadata &metadata,
                                         QString &error)
{
    logProcessing("readProcessedRgb open_file: %s", inputPath.toUtf8().constData());

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    raw.imgdata.params.output_bps = 16;
    raw.imgdata.params.use_camera_wb = 1;
    raw.imgdata.params.no_auto_bright = 1;
    raw.imgdata.params.no_auto_scale = 1;
    raw.imgdata.params.bright = 1.0f;
    raw.imgdata.params.gamm[0] = 1.0;
    raw.imgdata.params.gamm[1] = 1.0;
    raw.imgdata.params.output_color = 1;

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        logProcessing("processed unpack error %d: %s", result, error.toUtf8().constData());
        return false;
    }

    result = raw.dcraw_process();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        logProcessing("dcraw_process error %d: %s", result, error.toUtf8().constData());
        return false;
    }

    int imageError = LIBRAW_SUCCESS;
    libraw_processed_image_t *image = raw.dcraw_make_mem_image(&imageError);
    if (!image) {
        error = QString::fromUtf8(libraw_strerror(imageError));
        logProcessing("dcraw_make_mem_image failed %d: %s", imageError, error.toUtf8().constData());
        return false;
    }

    width = static_cast<int>(image->width);
    height = static_cast<int>(image->height);
    bitDepth = 16;

    if (image->type != LIBRAW_IMAGE_BITMAP || image->colors < 3 || width <= 0 || height <= 0) {
        raw.dcraw_clear_mem(image);
        error = QStringLiteral("LibRaw did not return a usable RGB image.");
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    rgbData.resize(pixelCount * 3);

    if (image->bits == 16) {
        const uint16_t *src = reinterpret_cast<const uint16_t *>(image->data);
        for (size_t i = 0; i < pixelCount; ++i) {
            rgbData[i * 3 + 0] = src[i * image->colors + 0];
            rgbData[i * 3 + 1] = src[i * image->colors + 1];
            rgbData[i * 3 + 2] = src[i * image->colors + 2];
        }
    } else if (image->bits == 8) {
        const uint8_t *src = image->data;
        for (size_t i = 0; i < pixelCount; ++i) {
            rgbData[i * 3 + 0] = static_cast<uint16_t>(src[i * image->colors + 0]) * 257u;
            rgbData[i * 3 + 1] = static_cast<uint16_t>(src[i * image->colors + 1]) * 257u;
            rgbData[i * 3 + 2] = static_cast<uint16_t>(src[i * image->colors + 2]) * 257u;
        }
    } else {
        raw.dcraw_clear_mem(image);
        error = QStringLiteral("Unsupported LibRaw RGB bit depth.");
        return false;
    }

    uint16_t minValue[3] = {65535, 65535, 65535};
    uint16_t maxValue[3] = {0, 0, 0};
    for (size_t i = 0; i < pixelCount; ++i) {
        for (int c = 0; c < 3; ++c) {
            const uint16_t value = rgbData[i * 3 + static_cast<size_t>(c)];
            if (value < minValue[c]) minValue[c] = value;
            if (value > maxValue[c]) maxValue[c] = value;
        }
    }

    logProcessing("readProcessedRgb completed: width=%d height=%d colors=%d bits=%d",
                  width, height, image->colors, image->bits);
    logProcessing("readProcessedRgb channel range: R=%u..%u G=%u..%u B=%u..%u",
                  minValue[0], maxValue[0],
                  minValue[1], maxValue[1],
                  minValue[2], maxValue[2]);
    raw.dcraw_clear_mem(image);
    return true;
}

bool SuperCCDProcessor::readLinearPlaneRgb(const QString &inputPath,
                                           int planeChannel,
                                           std::vector<uint16_t> &rgbData,
                                           int &width,
                                           int &height,
                                           int &bitDepth,
                                           SuperCCDMetadata &metadata,
                                           QString &error)
{
    logProcessing("readLinearPlaneRgb open_file: %s plane=%d", inputPath.toUtf8().constData(), planeChannel);

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        return false;
    }

    if (raw.imgdata.image == nullptr) {
        result = raw.raw2image();
        if (result != LIBRAW_SUCCESS) {
            error = QString::fromUtf8(libraw_strerror(result));
            return false;
        }
    }

    if (raw.imgdata.image == nullptr) {
        error = QStringLiteral("Unable to access raw image buffer.");
        return false;
    }

    const int activeW = raw.imgdata.sizes.width;
    const int activeH = raw.imgdata.sizes.height;
    const int analysisWidth = activeW - (activeW % 2);
    const int analysisHeight = activeH - (activeH % 2);
    const int fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;

    int minDiagX = INT_MAX;
    int minDiagY = INT_MAX;
    int maxDiagX = -1;
    int maxDiagY = -1;

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(analysisWidth) + static_cast<size_t>(x);
            if (srcIdx >= static_cast<size_t>(activeW) * static_cast<size_t>(activeH)) {
                continue;
            }
            if (raw.imgdata.image[srcIdx][planeChannel] == 0) {
                continue;
            }

            const int diagX = (x + y) >> 1;
            const int diagY = ((y - x) >> 1) + fujiWidth;
            if (diagX < minDiagX) minDiagX = diagX;
            if (diagY < minDiagY) minDiagY = diagY;
            if (diagX > maxDiagX) maxDiagX = diagX;
            if (diagY > maxDiagY) maxDiagY = diagY;
        }
    }

    if (minDiagX > maxDiagX || minDiagY > maxDiagY) {
        error = QStringLiteral("Selected raw plane is empty.");
        return false;
    }

    const int planeWidth = maxDiagX - minDiagX + 1;
    const int planeHeight = maxDiagY - minDiagY + 1;
    std::vector<uint16_t> plane(static_cast<size_t>(planeWidth) * static_cast<size_t>(planeHeight));
    std::vector<uint8_t> mask(static_cast<size_t>(planeWidth) * static_cast<size_t>(planeHeight));
    uint64_t packed = 0;
    uint64_t collisions = 0;

    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < analysisWidth; ++x) {
            const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(analysisWidth) + static_cast<size_t>(x);
            if (srcIdx >= static_cast<size_t>(activeW) * static_cast<size_t>(activeH)) {
                continue;
            }

            const uint16_t sample = raw.imgdata.image[srcIdx][planeChannel];
            if (sample == 0) {
                continue;
            }

            const int diagX = ((x + y) >> 1) - minDiagX;
            const int diagY = (((y - x) >> 1) + fujiWidth) - minDiagY;
            const size_t dstIdx = static_cast<size_t>(diagY) * static_cast<size_t>(planeWidth) +
                                  static_cast<size_t>(diagX);
            if (mask[dstIdx]) {
                collisions++;
            }
            plane[dstIdx] = sample;
            mask[dstIdx] = 1;
            packed++;
        }
    }

    fillSparsePlane(plane, mask, planeWidth, planeHeight);

    width = planeWidth;
    height = planeHeight;
    bitDepth = 16;
    rgbData.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3);
    for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
        const uint16_t value = plane[i];
        rgbData[i * 3 + 0] = value;
        rgbData[i * 3 + 1] = value;
        rgbData[i * 3 + 2] = value;
    }

    logProcessing("readLinearPlaneRgb completed: plane=%d width=%d height=%d packed=%llu collisions=%llu",
                  planeChannel,
                  width,
                  height,
                  static_cast<unsigned long long>(packed),
                  static_cast<unsigned long long>(collisions));
    return true;
}

// Export FujiCurve as CSV LUT file (compatible with RawTherapee and other editors)
bool SuperCCDMetadata::exportCurveToCsv(const QString &filePath) const
{
    if (!hasCurve) {
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }
    QTextStream out(&file);
    out << "Index,Value\n";
    for (int i = 0; i < 65536; ++i) {
        out << i << "," << curve.data()[i] << "\n";
    }
    file.close();
    return true;
}

// Export as 3DL LUT file (for DaVinci Resolve, Color Finale, etc.)
bool SuperCCDMetadata::exportCurveTo3dl(const QString &filePath) const
{
    if (!hasCurve) {
        return false;
    }
    std::ofstream file(filePath.toStdString(), std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    // 3DL format: 65x65x65 cube of RGB triples
    // Input is linear 0-65535, output is also 0-65535 mapped through curve
    // We'll create a reduced 17x17x17 cube for smaller file size
    const int size = 17;
    for (int b = 0; b < size; ++b) {
        for (int g = 0; g < size; ++g) {
            for (int r = 0; r < size; ++r) {
                // Map grid position to 0-65535 range
                unsigned short inR = static_cast<unsigned short>((r * 65535) / (size - 1));
                unsigned short inG = static_cast<unsigned short>((g * 65535) / (size - 1));
                unsigned short inB = static_cast<unsigned short>((b * 65535) / (size - 1));
                // Apply curve to each channel
                unsigned short outR = curve.data()[inR];
                unsigned short outG = curve.data()[inG];
                unsigned short outB = curve.data()[inB];
                // Output as text: R G B (0-255 range for compatibility)
                file << (outR >> 8) << " " << (outG >> 8) << " " << (outB >> 8) << "\n";
            }
        }
    }
    file.close();
    return true;
}

bool SuperCCDProcessor::readRaw(const QString &inputPath,
                                bool output12MP,
                                std::vector<uint16_t> &rawData,
                                int &width,
                                int &height,
                                int &bitDepth,
                                SuperCCDMetadata &metadata,
                                QString &error)
{
    logProcessing("readRaw open_file: %s", inputPath.toUtf8().constData());

    LibRaw raw;
    int result = raw.open_file(inputPath.toUtf8().constData());
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        logProcessing("open_file error %d: %s", result, error.toUtf8().constData());
        return false;
    }

    // Fill metadata early to use it for camera-specific dimension logic
    metadata.make = QString::fromUtf8(raw.imgdata.idata.make);
    metadata.model = QString::fromUtf8(raw.imgdata.idata.model);
    metadata.software = QString::fromUtf8(raw.imgdata.idata.software);
    metadata.dateTime = QString();
    metadata.iso = raw.imgdata.other.iso_speed;
    metadata.aperture = raw.imgdata.other.aperture;
    metadata.shutter = raw.imgdata.other.shutter;
    // Extract date/time if available
    if (raw.imgdata.other.timestamp > 0) {
        char dateBuf[32];
        struct tm *tm_info = localtime(&raw.imgdata.other.timestamp);
        strftime(dateBuf, sizeof(dateBuf), "%Y:%m:%d %H:%M:%S", tm_info);
        metadata.dateTime = QString::fromLatin1(dateBuf);
    }

    result = raw.unpack();
    if (result != LIBRAW_SUCCESS) {
        error = QString::fromUtf8(libraw_strerror(result));
        logProcessing("unpack error %d: %s", result, error.toUtf8().constData());
        return false;
    }

    auto &rawdata = raw.imgdata.rawdata;
    // Trust LibRaw's calculated active dimensions (after margins)
    int activeW = raw.imgdata.sizes.width;
    int activeH = raw.imgdata.sizes.height;
    bitDepth = 16; // LibRaw API changed; assume 16-bit raw samples by default

    logProcessing("sizes: rawW=%d rawH=%d activeW=%d activeH=%d", 
                  rawdata.sizes.raw_width, rawdata.sizes.raw_height, activeW, activeH);
    logProcessing("image sizes: iwidth=%d iheight=%d top=%d left=%d fujiWidth=%d isFujiRotated=%d",
                  raw.imgdata.sizes.iwidth,
                  raw.imgdata.sizes.iheight,
                  raw.imgdata.sizes.top_margin,
                  raw.imgdata.sizes.left_margin,
                  raw.get_internal_data_pointer()->internal_output_params.fuji_width,
                  raw.is_fuji_rotated());

    int availW = activeW;
    int availH = activeH;

    // For Fujifilm SuperCCD SR sensors (S3 Pro, S5 Pro), LibRaw typically provides S and R pixels 
    // as separate channels in the 4-channel image buffer.
    if (metadata.model.contains(QLatin1String("S3Pro"), Qt::CaseInsensitive) || 
        metadata.model.contains(QLatin1String("S5Pro"), Qt::CaseInsensitive)) {
        if (rawdata.sizes.raw_height < 2000) { 
            // We will stack S and R pixels vertically in our local rawData vector
            availH = activeH * 2;
        }
    }

    if (availW <= 0 || availH <= 0) {
        error = QStringLiteral("Invalid RAF raw dimensions or margins.");
        logProcessing("available area invalid: availW=%d availH=%d", availW, availH);
        return false;
    }

    // Use the full available sensor width/height while we inspect the unpacked
    // SuperCCD sample placement. We later remap this to a Bayer-like plane.
    width = availW;
    height = availH;
    if (width % 2 != 0) width--;
    if (height % 2 != 0) height--;

    if (width <= 0 || height <= 0) {
        error = QStringLiteral("Invalid RAF raw dimensions.");
        return false;
    }

    rawData.resize(static_cast<size_t>(width) * static_cast<size_t>(height));

    // For SuperCCD SR, we need the 4-channel image buffer to get S and R pixels
    if (raw.imgdata.image == nullptr) {
        result = raw.raw2image();
        if (result != LIBRAW_SUCCESS) {
            error = QString::fromUtf8(libraw_strerror(result));
            return false;
        }
    }

    if (raw.imgdata.image == nullptr) {
        error = QStringLiteral("Unable to access raw image buffer.");
        return false;
    }

    logProcessing("LibRaw image buffer ready; filling rawData vector");

    const int analysisHeight = activeH - (activeH % 2);
    uint64_t nonZeroByChannel[4] = {0, 0, 0, 0};
    uint64_t colorByCfa[4] = {0, 0, 0, 0};
    uint64_t nonZeroSelected = 0;
    const int fujiWidth = raw.get_internal_data_pointer()->internal_output_params.fuji_width;
    const int fujiLayout = raw.get_internal_data_pointer()->unpacker_data.fuji_layout;
    int minX[4] = {INT_MAX, INT_MAX, INT_MAX, INT_MAX};
    int minY[4] = {INT_MAX, INT_MAX, INT_MAX, INT_MAX};
    int maxX[4] = {-1, -1, -1, -1};
    int maxY[4] = {-1, -1, -1, -1};
    int minDenseX = INT_MAX;
    int minDenseY = INT_MAX;
    int maxDenseX = -1;
    int maxDenseY = -1;
    int minDiagX = INT_MAX;
    int minDiagY = INT_MAX;
    int maxDiagX = -1;
    int maxDiagY = -1;
    int minHybridX = INT_MAX;
    int minHybridY = INT_MAX;
    int maxHybridX = -1;
    int maxHybridY = -1;
    uint64_t candidateMismatch[4] = {};
    uint64_t modCounts[4][4][4] = {};
    char occupancyMap[9][9] = {};
    for (int my = 0; my < 8; ++my) {
        for (int mx = 0; mx < 8; ++mx) {
            occupancyMap[my][mx] = '.';
        }
        occupancyMap[my][8] = '\0';
    }
    for (int y = 0; y < analysisHeight; ++y) {
        for (int x = 0; x < width; ++x) {
            // Use compact indexing for the de-margined LibRaw image buffer
            size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
            int color = raw.COLOR(y, x);
            if (color < 0 || color > 3) {
                color = 0;
            }
            if (srcIdx < (size_t)activeW * activeH) {
                colorByCfa[color]++;
                for (int c = 0; c < 4; ++c) {
                    if (raw.imgdata.image[srcIdx][c] != 0) {
                        nonZeroByChannel[c]++;
                        if (x < minX[c]) minX[c] = x;
                        if (y < minY[c]) minY[c] = y;
                        if (x > maxX[c]) maxX[c] = x;
                        if (y > maxY[c]) maxY[c] = y;
                        int denseY = 0;
                        int denseX = 0;
                        if (fujiLayout) {
                            denseY = fujiWidth - 1 - x + (y >> 1);
                            denseX = x + ((y + 1) >> 1);
                        } else {
                            denseY = fujiWidth - 1 + y - (x >> 1);
                            denseX = y + ((x + 1) >> 1);
                        }
                        if (denseX < minDenseX) minDenseX = denseX;
                        if (denseY < minDenseY) minDenseY = denseY;
                        if (denseX > maxDenseX) maxDenseX = denseX;
                        if (denseY > maxDenseY) maxDenseY = denseY;
                        int diagX = (x + y) >> 1;
                        int diagY = ((y - x) >> 1) + fujiWidth;
                        if (diagX < minDiagX) minDiagX = diagX;
                        if (diagY < minDiagY) minDiagY = diagY;
                        if (diagX > maxDiagX) maxDiagX = diagX;
                        if (diagY > maxDiagY) maxDiagY = diagY;
                        int hybridX = denseX;
                        int hybridY = diagY;
                        if (hybridX < minHybridX) minHybridX = hybridX;
                        if (hybridY < minHybridY) minHybridY = hybridY;
                        if (hybridX > maxHybridX) maxHybridX = hybridX;
                        if (hybridY > maxHybridY) maxHybridY = hybridY;
                        const int outputColor = (c == 3) ? 1 : c;
                        const int parityOptions[4] = {x & 1, y & 1, (x + y) & 1, c & 1};
                        for (int p = 0; p < 4; ++p) {
                            int outYParity = diagY & 1;
                            int outXParity = parityOptions[p];
                            int cfaColor = (outYParity == 0)
                                               ? (outXParity == 0 ? 0 : 1)
                                               : (outXParity == 0 ? 1 : 2);
                            if (cfaColor != outputColor) {
                                candidateMismatch[p]++;
                            }
                        }
                        modCounts[c][y & 3][x & 3]++;
                        if (y < 8 && x < 8) {
                            occupancyMap[y][x] = static_cast<char>('0' + c);
                        }
                    }
                }
                if (raw.imgdata.image[srcIdx][color] != 0) {
                    nonZeroSelected++;
                }
            }

        }
    }

    logProcessing("LibRaw color stats: cdesc=%s filters=0x%x colors=%d",
                  raw.imgdata.idata.cdesc,
                  raw.imgdata.idata.filters,
                  raw.imgdata.idata.colors);
    logProcessing("CFA color counts: c0=%llu c1=%llu c2=%llu c3=%llu selectedNonZero=%llu",
                  static_cast<unsigned long long>(colorByCfa[0]),
                  static_cast<unsigned long long>(colorByCfa[1]),
                  static_cast<unsigned long long>(colorByCfa[2]),
                  static_cast<unsigned long long>(colorByCfa[3]),
                  static_cast<unsigned long long>(nonZeroSelected));
    logProcessing("Image channel nonzero counts: ch0=%llu ch1=%llu ch2=%llu ch3=%llu",
                  static_cast<unsigned long long>(nonZeroByChannel[0]),
                  static_cast<unsigned long long>(nonZeroByChannel[1]),
                  static_cast<unsigned long long>(nonZeroByChannel[2]),
                  static_cast<unsigned long long>(nonZeroByChannel[3]));
    logProcessing("Fuji dense bbox: layout=%d x=%d..%d y=%d..%d size=%dx%d",
                  fujiLayout,
                  minDenseX,
                  maxDenseX,
                  minDenseY,
                  maxDenseY,
                  maxDenseX >= minDenseX ? (maxDenseX - minDenseX + 1) : 0,
                  maxDenseY >= minDenseY ? (maxDenseY - minDenseY + 1) : 0);
    logProcessing("Fuji diagonal bbox: x=%d..%d y=%d..%d size=%dx%d",
                  minDiagX,
                  maxDiagX,
                  minDiagY,
                  maxDiagY,
                  maxDiagX >= minDiagX ? (maxDiagX - minDiagX + 1) : 0,
                  maxDiagY >= minDiagY ? (maxDiagY - minDiagY + 1) : 0);
    logProcessing("Fuji hybrid bbox: x=%d..%d y=%d..%d size=%dx%d",
                  minHybridX,
                  maxHybridX,
                  minHybridY,
                  maxHybridY,
                  maxHybridX >= minHybridX ? (maxHybridX - minHybridX + 1) : 0,
                  maxHybridY >= minHybridY ? (maxHybridY - minHybridY + 1) : 0);
    logProcessing("Fuji pack CFA mismatches: xParity=%llu yParity=%llu xyParity=%llu channelParity=%llu",
                  static_cast<unsigned long long>(candidateMismatch[0]),
                  static_cast<unsigned long long>(candidateMismatch[1]),
                  static_cast<unsigned long long>(candidateMismatch[2]),
                  static_cast<unsigned long long>(candidateMismatch[3]));
    logProcessing("Nonzero channel 8x8 map: %s/%s/%s/%s/%s/%s/%s/%s",
                  occupancyMap[0], occupancyMap[1], occupancyMap[2], occupancyMap[3],
                  occupancyMap[4], occupancyMap[5], occupancyMap[6], occupancyMap[7]);
    for (int c = 0; c < 4; ++c) {
        logProcessing("Channel %d bbox: x=%d..%d y=%d..%d", c, minX[c], maxX[c], minY[c], maxY[c]);
        logProcessing("Channel %d mod4 rows: [%llu,%llu,%llu,%llu] [%llu,%llu,%llu,%llu] [%llu,%llu,%llu,%llu] [%llu,%llu,%llu,%llu]",
                      c,
                      static_cast<unsigned long long>(modCounts[c][0][0]), static_cast<unsigned long long>(modCounts[c][0][1]),
                      static_cast<unsigned long long>(modCounts[c][0][2]), static_cast<unsigned long long>(modCounts[c][0][3]),
                      static_cast<unsigned long long>(modCounts[c][1][0]), static_cast<unsigned long long>(modCounts[c][1][1]),
                      static_cast<unsigned long long>(modCounts[c][1][2]), static_cast<unsigned long long>(modCounts[c][1][3]),
                      static_cast<unsigned long long>(modCounts[c][2][0]), static_cast<unsigned long long>(modCounts[c][2][1]),
                      static_cast<unsigned long long>(modCounts[c][2][2]), static_cast<unsigned long long>(modCounts[c][2][3]),
                      static_cast<unsigned long long>(modCounts[c][3][0]), static_cast<unsigned long long>(modCounts[c][3][1]),
                      static_cast<unsigned long long>(modCounts[c][3][2]), static_cast<unsigned long long>(modCounts[c][3][3]));
    }

    if (output12MP && fujiWidth > 0 && minDiagX <= maxDiagX && minDiagY <= maxDiagY) {
        const int diagWidth = maxDiagX - minDiagX + 1;
        const int diagHeight = maxDiagY - minDiagY + 1;
        const int planeWidth = ((diagWidth + 1) / 2) * 2;
        std::vector<uint16_t> planeG1(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint16_t> planeR(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint16_t> planeB(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint16_t> planeG2(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint8_t> maskG1(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint8_t> maskR(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint8_t> maskB(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        std::vector<uint8_t> maskG2(static_cast<size_t>(planeWidth) * static_cast<size_t>(diagHeight));
        uint64_t packed = 0;
        uint64_t collisions = 0;

        for (int y = 0; y < analysisHeight; ++y) {
            for (int x = 0; x < width; ++x) {
                const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                if (srcIdx >= static_cast<size_t>(activeW) * static_cast<size_t>(activeH)) {
                    continue;
                }

                const int diagX = ((x + y) >> 1) - minDiagX;
                const int diagY = (((y - x) >> 1) + fujiWidth) - minDiagY;
                if (diagX < 0 || diagX >= diagWidth || diagY < 0 || diagY >= diagHeight) {
                    continue;
                }

                for (int c = 0; c < 4; ++c) {
                    const uint16_t sample = raw.imgdata.image[srcIdx][c];
                    if (sample == 0) {
                        continue;
                    }

                    std::vector<uint16_t> *plane = nullptr;
                    std::vector<uint8_t> *mask = nullptr;
                    switch (c) {
                    case 3:
                        plane = &planeG1;
                        mask = &maskG1;
                        break;
                    case 0:
                        plane = &planeR;
                        mask = &maskR;
                        break;
                    case 2:
                        plane = &planeB;
                        mask = &maskB;
                        break;
                    case 1:
                        plane = &planeG2;
                        mask = &maskG2;
                        break;
                    default:
                        continue;
                    }

                    const size_t dstIdx = static_cast<size_t>(diagY) * static_cast<size_t>(planeWidth) +
                                          static_cast<size_t>(diagX);
                    if ((*mask)[dstIdx]) {
                        collisions++;
                    }
                    (*plane)[dstIdx] = sample;
                    (*mask)[dstIdx] = 1;
                    packed++;
                }
            }
        }

        fillSparsePlane(planeG1, maskG1, planeWidth, diagHeight);
        fillSparsePlane(planeR, maskR, planeWidth, diagHeight);
        fillSparsePlane(planeB, maskB, planeWidth, diagHeight);
        fillSparsePlane(planeG2, maskG2, planeWidth, diagHeight);

        const int outWidth = planeWidth * 2;
        const int outHeight = diagHeight * 2;
        std::vector<uint16_t> denseData(static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight));
        for (int py = 0; py < diagHeight; ++py) {
            for (int px = 0; px < planeWidth; ++px) {
                const size_t planeIdx = static_cast<size_t>(py) * static_cast<size_t>(planeWidth) +
                                        static_cast<size_t>(px);
                denseData[static_cast<size_t>(py * 2) * static_cast<size_t>(outWidth) +
                          static_cast<size_t>(px * 2)] = planeG1[planeIdx];
                denseData[static_cast<size_t>(py * 2) * static_cast<size_t>(outWidth) +
                          static_cast<size_t>(px * 2 + 1)] = planeR[planeIdx];
                denseData[static_cast<size_t>(py * 2 + 1) * static_cast<size_t>(outWidth) +
                          static_cast<size_t>(px * 2)] = planeB[planeIdx];
                denseData[static_cast<size_t>(py * 2 + 1) * static_cast<size_t>(outWidth) +
                          static_cast<size_t>(px * 2 + 1)] = planeG2[planeIdx];
            }
        }

        width = outWidth;
        height = outHeight;
        rawData.swap(denseData);
        logProcessing("Direct SuperCCD remap to Bayer-like CFA: planeWidth=%d planeHeight=%d outWidth=%d outHeight=%d packed=%llu collisions=%llu",
                      planeWidth,
                      diagHeight,
                      width,
                      height,
                      static_cast<unsigned long long>(packed),
                      static_cast<unsigned long long>(collisions));
    } else if (fujiWidth > 0 && minDiagX <= maxDiagX && minDiagY <= maxDiagY) {
        const int diagWidth = maxDiagX - minDiagX + 1;
        const int diagHeight = maxDiagY - minDiagY + 1;
        const int denseWidth = ((diagWidth + 1) / 2) * 2;
        const int denseHeight = diagHeight * 2;
        std::vector<uint16_t> denseData(static_cast<size_t>(denseWidth) * static_cast<size_t>(denseHeight));
        uint64_t packed = 0;
        uint64_t collisions = 0;
        uint64_t parityViolations = 0;

        for (int y = 0; y < analysisHeight; ++y) {
            for (int x = 0; x < width; ++x) {
                const size_t srcIdx = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
                if (srcIdx >= static_cast<size_t>(activeW) * static_cast<size_t>(activeH)) {
                    continue;
                }

                const int diagX = ((x + y) >> 1) - minDiagX;
                const int diagY = (((y - x) >> 1) + fujiWidth) - minDiagY;
                if (diagX < 0 || diagX >= diagWidth || diagY < 0 || diagY >= diagHeight) {
                    continue;
                }

                const int rowParity = diagY & 1;

                for (int c = 0; c < 4; ++c) {
                    const uint16_t sample = raw.imgdata.image[srcIdx][c];
                    if (sample == 0) {
                        continue;
                    }

                    int blockX = 0;
                    int rowOffset = 0;
                    int xOffset = 0;
                    switch (c) {
                    case 3: // G for the first row of a GRBG block
                        if ((diagX & 1) == rowParity) {
                            parityViolations++;
                        }
                        blockX = (diagX - (1 - rowParity)) / 2;
                        rowOffset = 0;
                        xOffset = 0;
                        break;
                    case 0: // R
                        if ((diagX & 1) == rowParity) {
                            parityViolations++;
                        }
                        blockX = (diagX - (1 - rowParity)) / 2;
                        rowOffset = 0;
                        xOffset = 1;
                        break;
                    case 2: // B
                        if ((diagX & 1) != rowParity) {
                            parityViolations++;
                        }
                        blockX = (diagX - rowParity) / 2;
                        rowOffset = 1;
                        xOffset = 0;
                        break;
                    case 1: // G for the second row of a GRBG block
                        if ((diagX & 1) != rowParity) {
                            parityViolations++;
                        }
                        blockX = (diagX - rowParity) / 2;
                        rowOffset = 1;
                        xOffset = 1;
                        break;
                    default:
                        continue;
                    }

                    if (blockX < 0 || blockX >= (denseWidth / 2)) {
                        continue;
                    }

                    const int outX = blockX * 2 + xOffset;
                    const int outY = diagY * 2 + rowOffset;
                    const size_t dstIdx = static_cast<size_t>(outY) * static_cast<size_t>(denseWidth) +
                                          static_cast<size_t>(outX);
                    if (denseData[dstIdx] != 0) {
                        collisions++;
                    }
                    denseData[dstIdx] = sample;
                    packed++;
                }
            }
        }

        width = denseWidth;
        height = denseHeight;
        rawData.swap(denseData);
        logProcessing("Packed Fuji sparse image to Bayer-like CFA: width=%d height=%d packed=%llu collisions=%llu parityViolations=%llu",
                      width,
                      height,
                      static_cast<unsigned long long>(packed),
                      static_cast<unsigned long long>(collisions),
                      static_cast<unsigned long long>(parityViolations));
    }

    logProcessing("readRaw completed: width=%d height=%d bitDepth=%d", width, height, bitDepth);

    return true;
}

bool SuperCCDProcessor::reconstructSuperCCD(const std::vector<uint16_t> &rawData,
                                            int width,
                                            int height,
                                            bool output12MP,
                                            std::vector<uint16_t> &outputData,
                                            int &outWidth,
                                            int &outHeight,
                                            QString &error)
{
    if (width <= 0 || height <= 0) {
        error = QStringLiteral("Invalid raw image size.");
        return false;
    }

    // The 12 MP path is now produced directly in readRaw(). The 6 MP path
    // still returns the packed half-width Bayer-like CFA plane.
    outWidth = output12MP ? width : width;
    outHeight = height;

    if (outWidth == 0 || outHeight == 0) {
        error = QStringLiteral("Image dimensions too small.");
        return false;
    }

    outputData.resize(static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight));

    if (!output12MP) {
        for (size_t i = 0; i < outputData.size() && i < rawData.size(); ++i) {
            outputData[i] = rawData[i];
        }
        return true;
    }

    for (size_t i = 0; i < outputData.size() && i < rawData.size(); ++i) {
        outputData[i] = rawData[i];
    }

    return true;
}
