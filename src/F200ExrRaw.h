#ifndef F200EXRRAW_H
#define F200EXRRAW_H

#include "SuperCCDProcessor.h"

#include <QByteArray>
#include <QDateTime>
#include <QImage>
#include <QString>

#include <array>
#include <cstdint>
#include <vector>

// Fujifilm FinePix F200EXR raw dumps.
//
// The F200EXR never shipped with RAW support. A firmware patch makes it write the
// sensor readout as DSCFnnnn.RAW next to the usual JPEG, which takes the next
// sequence number. The file has no header and no metadata of its own:
//
//   * 2880 x 2172 samples, 16-bit little-endian, 14-bit data (white 16383)
//   * plain RGGB Bayer from sample (0, 0)
//   * columns 4..27 and rows 0..19 / 2151..2171 are optically black
//   * row 20 is a calibration line and row 21 is empty
//   * the image area is rows 23..2150 and columns 29..2851
//
// It is one pixel set of the Super CCD EXR, read out the same way as the
// FinePix S200EXR, whose RAF frame is 2880 x 2128 with the image in all rows. So
// a dump can be decoded on its own, or re-wrapped as an S200EXR RAF that every
// raw converter already knows.
//
// Everything the dump lacks (date, exposure, orientation, white balance and the
// exposure the camera rendered) is taken from the companion JPEG.
namespace superccd::f200exr {

constexpr int kDumpWidth = 2880;
constexpr int kDumpHeight = 2172;
constexpr qint64 kDumpBytes = static_cast<qint64>(kDumpWidth) * kDumpHeight * 2; // 12,510,720
// EXR SN shots write only a DSCFn.AM, with 22 more rows (12,637,440 bytes): the
// two pixel sets already averaged pair by pair into one, laid out like a .RAW
// in its first 2172 rows (the first 22 rows hold no image; the rows after 2172
// are whatever followed the buffer in memory).
constexpr int kSnDumpHeight = kDumpHeight + 22;
constexpr qint64 kSnDumpBytes = static_cast<qint64>(kDumpWidth) * kSnDumpHeight * 2;
constexpr uint16_t kWhiteLevel = 16383;

// The decoded area, chosen so that the CFA starts G B / R G (GBRG), the layout
// the DNG writer and the AMaZE demosaic expect.
constexpr int kCfaTop = 23;
constexpr int kCfaLeft = 30;
constexpr int kCfaWidth = 2822;
constexpr int kCfaHeight = 2128;

// FinePix S200EXR ColorMatrix1 (XYZ D65 -> camera), as published by Adobe.
constexpr std::array<double, 9> kS200ExrColorMatrix = {
    1.1401, -0.4498, -0.1312,
    -0.5088, 1.2751, 0.2613,
    -0.0838, 0.1568, 0.5941};

// Typical daylight neutral, used when no companion JPEG is available.
constexpr std::array<double, 3> kDefaultNeutral = {0.505, 1.0, 0.59};

// True for files that look like an F200EXR dump: a .RAW of the exact size the
// camera writes, or the .AM of an EXR SN shot (which has no .RAW).
bool isRawDump(const QString &path);

// True for the .AM of an EXR SN shot.
bool isSnDump(const QString &path);

// True for a RAF in the FinePix S200EXR format: the RAFs this module writes from
// F200EXR dumps (which open again as the dumps they came from), and camera
// S200EXR files, which have the same sensor readout.
bool isS200ExrRaf(const QString &path);

// Finds the JPEG the camera wrote for the same shot: the next sequence number in
// the same folder, or in the next DCIM folder after a folder roll-over. Returns
// an empty string when there is none.
QString findCompanionJpeg(const QString &rawPath);

struct JpegInfo {
    SuperCCDMetadata metadata; // make, model, exposure, date, flip
    int orientation = 1;       // EXIF orientation
    int developmentDynamicRange = 0; // Fuji maker note 0x1403: set by hand; 0 = not recorded
    int autoDynamicRange = 0;  // Fuji maker note 0x140b: chosen by the camera; 0 = not recorded
    int filmMode = -1;         // Fuji maker note 0x1401; -1 = not recorded
    int saturation = -1;       // Fuji maker note 0x1003, which also marks B&W; -1 = not recorded
    int exrMode = 0; // Fuji maker note 0x1034: 0x100 HR, 0x200 SN, 0x300 DR; 0 = not EXR
    int pictureMode = -1; // Fuji maker note 0x1031 (dial / scene mode); -1 = not recorded
    int exrAuto = -1;     // Fuji maker note 0x1033: 0 = EXR Auto chose the mode, 1 = set by hand
    // Fuji maker note 0x0010 (internal serial number), which identifies the camera
    // body; its sensor defects are kept per body. Empty when not recorded.
    QString cameraSerial;
    int imageWidth = 0;
    int imageHeight = 0;
};

// The dynamic range the photo was taken at, in percent: the manual setting when
// there is one, otherwise the one the camera chose. 0 when not recorded.
int dynamicRangePercent(const JpegInfo &info);

// The film simulation as shown to the user ("Provia", "Velvia", "B&W"...); empty
// when not recorded.
QString filmModeName(const JpegInfo &info);

// The shooting mode as shown to the user ("EXR DR", "Manual", "Program AE"...),
// from the Fuji maker note fields; empty when not recorded.
QString shootingModeName(const JpegInfo &info);

// Reads the EXIF fields this module needs from a JPEG file in memory.
bool parseJpegExif(const QByteArray &jpeg, JpegInfo &info, QString *error = nullptr);

// Rewrites the IFD0 Model tag inside the JPEG's EXIF. The new model must not be
// longer than the old one; the remainder is zero filled. Only the tag value is
// touched, so the Software tag (which also names the camera) keeps the truth.
bool retagJpegModel(QByteArray &jpeg, const QByteArray &newModel, QString *error = nullptr);

struct Capture {
    QString inputPath;
    QDateTime lastModifiedUtc;
    qint64 fileSize = -1;
    bool valid = false;

    std::vector<uint16_t> samples; // The whole dump, kDumpWidth x kDumpHeight

    // Black level per CFA position of the dump: index (row & 1) * 2 + (col & 1).
    std::array<double, 4> black = {512.0, 512.0, 512.0, 512.0};
    double blackNoise = 80.0; // Read noise in ADU, measured on the masked columns

    QString jpegPath;
    QByteArray embeddedJpeg; // Camera JPEG taken from a RAF, when loaded from one
    JpegInfo jpeg;
    bool hasJpeg = false;

    // Camera neutral in camera RGB (G = 1), and whether it came from the JPEG.
    std::array<double, 3> neutral = kDefaultNeutral;
    bool neutralFromJpeg = false;
    // Stops to add so that the raw opens at the brightness of the camera JPEG.
    double baselineEv = 0.0;
    bool baselineFromJpeg = false;
    int matchedBlocks = 0;

    SuperCCDMetadata metadata; // Ready for the scene and the DNG writer

    // The second EXR pixel set ("main", DSCFn.AM, written by firmware v5 one
    // number before the .RAW). Same format as the .RAW. Each of its photosites
    // sits half a pixel down and right of the .RAW photosite with the same
    // index, so the two sets together form a 45-degree lattice of twice the
    // density.
    QString mainPath;
    bool hasMain = false;
    std::vector<uint16_t> mainSamples;
    std::array<double, 4> mainBlack = {512.0, 512.0, 512.0, 512.0};
    double mainBlackNoise = 80.0;
    // Exposure of the main set relative to the .RAW set, per colour R, G, B
    // (1.0 when both were exposed alike, as in M and P modes).
    std::array<double, 3> mainGain = {1.0, 1.0, 1.0};

    // Response of each CFA position (dump parity), measured on the image. The
    // two greens of one set do not read alike (a few ADU of offset and up to
    // ~1% of gain); in pushed shadows that leaves a 2-pixel grid. parityGain
    // brings the .RAW set's second green to its first (its offset is in
    // black); mainParityGain brings each .AM position to the same .RAW one
    // (its offset is in mainBlack).
    std::array<double, 4> parityGain = {1.0, 1.0, 1.0, 1.0};
    std::array<double, 4> mainParityGain = {1.0, 1.0, 1.0, 1.0};
};

// Finds the .AM file of the same shot (one sequence number before the .RAW,
// same folder or the previous DCIM folder). Empty when there is none.
QString findCompanionMain(const QString &rawPath);

// Reads the dump and its companion JPEG and fills every field of the capture.
// Missing JPEG data is not an error: defaults are used and the result says so.
bool loadCapture(const QString &rawPath, Capture &capture, QString &error);

// Combines the two demosaiced sets (camera RGB, interleaved, each
// kCfaWidth x kCfaHeight) on their shared 45-degree lattice and resamples it to
// a square grid with sqrt(2) times the linear resolution of one set.
void mergeSets(const std::vector<float> &subRgb,
               const std::vector<float> &mainRgb,
               std::vector<float> &merged,
               int &width,
               int &height);

// How the two pixel sets of a shot are combined.
enum class MergeMode {
    SingleSet,    // Only the .RAW set (no .AM, or merging turned off)
    Resolution,   // Both sets exposed alike (M, P, Auto, scene modes, EXR HR):
                  // joint demosaic on the 45-degree lattice, about 12 MP
    DynamicRange  // EXR DR: the .AM set is exposed about 2 EV shorter and
                  // extends the highlights of the .RAW set, as R does for S
};

// Picks the merge for a capture. The measured exposure ratio decides; the EXR
// mode from the JPEG is only reported.
MergeMode chooseMergeMode(const Capture &capture, bool useBothSets);
const char *mergeModeName(MergeMode mode);

// A photosite of one pixel set, in the decoded CFA area (kCfaWidth x kCfaHeight):
// set 0 is the .RAW set, set 1 the .AM set (half a photosite down and right).
struct Photosite {
    int set = 0;
    int row = 0;
    int col = 0;
    bool operator==(const Photosite &o) const { return set == o.set && row == o.row && col == o.col; }
};

struct DevelopOptions {
    // Sensor defects (hot, stuck or dead photosites) are replaced from their
    // same-colour neighbours before demosaicing: the ones found on the shot when
    // removeDefects is set, and always the ones in knownDefects (the map saved
    // for the camera body).
    bool removeDefects = true;
    std::vector<Photosite> knownDefects;
    bool useBothSets = true;
    bool jointDemosaic = true; // Resolution mode: green across sets (false = per set only)
    // DynamicRange mode: where the .AM set takes over, in normalized .RAW
    // levels, with the same meaning as the S3 S->R transition controls.
    double transitionStart = 0.90;
    double transitionWidth = 0.20;
    double transitionSmoothness = 0.5;
};

struct DevelopResult {
    MergeMode mode = MergeMode::SingleSet;
    int width = 0;
    int height = 0;
    std::vector<float> rgb; // Camera RGB, interleaved, 1.0 = .RAW white, WB not applied
    double peak = 1.0;      // Highest level in the data, 1.0 = .RAW white
    std::array<float, 3> ceiling = {1.0f, 1.0f, 1.0f}; // Level where each channel stops recording
    // Level where the data stopped recording before the highlights over it
    // were rebuilt (ceiling is then out of reach: nothing left to rebuild).
    std::array<float, 3> recorded = {1.0e9f, 1.0e9f, 1.0e9f};
    size_t blendedSites = 0;  // DynamicRange: sites that mix in the .AM set
    size_t replacedSites = 0; // DynamicRange: sites taken from the .AM set alone
    size_t repairedPhotosites = 0; // Defects replaced, both sets
};

// Photosites of one set's normalized CFA (1.0 = white) that stand out from all
// their same-colour neighbours while the photosites around them of the other
// colours show nothing: the lens spreads any real point of light over several
// photosites, a defect is one photosite alone. readNoise and shotNoise give
// the noise deviation sqrt(read^2 + shot * level) in the same units.
std::vector<Photosite> findDefects(const std::vector<float> &cfa, int set, double readNoise, double shotNoise);

// The defects findDefects sees in both sets of a capture.
std::vector<Photosite> detectCaptureDefects(const Capture &capture);

// For marking defects by hand: the photosite of either set within about three
// photosites of a position in .RAW-set CFA coordinates that stands out most
// from its neighbours. False when none stands out from the noise.
bool findDefectNear(const Capture &capture, double row, double col, Photosite &found);

// Saved defect maps, one per camera body (model and the serial number from the
// JPEG maker note), as JSON in the app data folder (or $SUPERCCD_DEFECT_MAP_DIR).
QString defectMapKey(const Capture &capture);
std::vector<Photosite> loadDefectMap(const QString &key);
bool saveDefectMap(const QString &key, const std::vector<Photosite> &defects); // Empty removes it

// Photosites found in at least minimumShots of the given per-shot lists: the
// fixed defects of the sensor, as opposed to bright detail of one picture.
std::vector<Photosite> recurringDefects(const std::vector<std::vector<Photosite>> &perShot, int minimumShots);

// Demosaics a capture with the merge its shot calls for.
bool developCapture(const Capture &capture,
                    const DevelopOptions &options,
                    DevelopResult &result,
                    QString &error);

// DynamicRange mode on the .RAW grid: the GBRG CFA (kCfaWidth x kCfaHeight) of
// the .RAW set with the .AM set projected onto its sites and blended in towards
// clipping. 1.0 = .RAW white; highlights continue to about 1 / gain.
// clipped, when given, flags the sites whose .AM data clipped in the raw.
void mergeDynamicRangeCfa(const Capture &capture,
                          const DevelopOptions &options,
                          std::vector<float> &cfa,
                          DevelopResult &stats,
                          std::vector<uint8_t> *clipped = nullptr);

// Reads only what the file list needs: the JPEG's metadata and a thumbnail.
bool readListInfo(const QString &rawPath,
                  SuperCCDMetadata &metadata,
                  QImage *thumbnail,
                  QString *error);

// The GBRG CFA of the image area, raw codes (black not subtracted).
void extractCfa(const Capture &capture, std::vector<uint16_t> &cfa);
void extractCfa(const std::vector<uint16_t> &samples, std::vector<uint16_t> &cfa);

// Black levels of the extracted CFA in DNG order (row-major 2 x 2, GBRG).
std::array<double, 4> cfaBlackLevels(const Capture &capture);
std::array<double, 4> cfaBlackLevels(const std::array<double, 4> &dumpBlack);

// Writes a FinePix S200EXR RAF: the camera JPEG (EXIF model set to S200EXR) as
// the embedded preview, a CFA header with this shot's white balance and black
// levels, and the pixel data in the two CFA slots as in a camera file: the
// main set (.AM) in slot 1 and the .RAW set in slot 2, or the .RAW set in both
// when there is no .AM.
bool writeRaf(const Capture &capture, const QString &outputPath, QString &error);

} // namespace superccd::f200exr

#endif // F200EXRRAW_H
