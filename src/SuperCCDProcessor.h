#ifndef SUPERCCDPROCESSOR_H
#define SUPERCCDPROCESSOR_H

#include "SceneRender.h"
#include "SrMerge.h"

#include <QString>
#include <QStringList>
#include <QImage>
#include <QDateTime>
#include <array>
#include <memory>
#include <vector>

namespace superccd::f200exr {
struct Capture;
}

enum class PreviewMethod {
    Reconstruction,    // Old 12MP+6MP reconstruction pipeline
    AmazeDebayer       // Experimental 6MP pipeline that runs AMaZE demosaicing on the merged S/R CFA
};

enum class ExportMode {
    RawCfa6MP,
    Linear12MPExperimental
};

struct ConversionSettings {
    ExportMode exportMode = ExportMode::RawCfa6MP;
    PreviewMethod previewMethod = PreviewMethod::AmazeDebayer;
    int previewRotation = 0;
    double rHeadroomScale = 1.0;
    // S-brightness at which the S->R merge starts, in normalized S (0..1).
    // Pixels darker than this are pure S.
    double rTransitionStart = 0.90;
    // Width of the S->R transition in normalized S units (0..~0.4). The
    // end of the merge (blendEnd) is clamp(blendStart + width, 0, 1.0) so
    // the slider stays meaningful across its full range.
    double rTransitionDelay = 0.20;
    double rTransitionSmoothness = 0.5;
    // R pixel noise reduction. 0..1 strength value.
    // rLumaNoiseReduction reduces luma noise in the R plane before merging.
    double rLumaNoiseReduction = 0.0;
    // Noise reduction of the developed scene (SceneDenoise.h), 0..1 each: 0 is
    // off, 0.5 the statistically best strength, 1.0 twice that.
    double lumaNoiseReduction = 0.0;
    double chromaNoiseReduction = 0.0;
    double linearChromaSuppression = 1.0;
    bool correctPreviewOutliers = false;
    bool exportPlaneImages = false;  // Export S and R plane images alongside merged DNG
    // F200EXR: combine both EXR pixel sets (.RAW and .AM) when both exist.
    bool f200UseBothSets = true;
    // F200EXR resolution merge: rebuild green across both sets (false = each set alone).
    bool f200JointDemosaic = true;
    // F200EXR: replace dead and hot photosites (the camera's saved map, plus the
    // clear cases found on the shot) before demosaicing.
    bool removeDefects = true;
};

struct SuperCCDMetadata {
    QString make;
    QString model;
    QString lensModel;
    QString software;
    // Shooting mode as the camera recorded it (F200EXR: "EXR DR", "Manual",
    // "Program AE"...). Empty when unknown.
    QString shootingMode;
    // F200EXR film simulation ("Provia", "Velvia", "B&W"...). Empty when unknown.
    QString filmMode;
    // F200EXR dynamic range setting in percent (100, 200, 400, 800), whether the
    // camera chose it, and whether the photo was taken in EXR DR mode.
    int dynamicRangePercent = 0;
    bool dynamicRangeAuto = false;
    bool exrDynamicRangeMode = false;
    QString dateTime;
    int iso = 0;
    double shutter = 0.0;
    double aperture = 0.0;
    double focalLength = 0.0;
    uint16_t whiteLevel = 0;
    std::array<double, 4> blackLevels = {0.0, 0.0, 0.0, 0.0};
    bool hasBlackLevels = false;
    std::array<double, 3> asShotNeutral = {1.0, 1.0, 1.0};
    bool hasAsShotNeutral = false;
    double asShotTint = 0.0;  // Tint adjustment for green channel balance
    std::array<double, 9> colorMatrix1 = {
        1.0, 0.0, 0.0,
        0.0, 1.0, 0.0,
        0.0, 0.0, 1.0
    };
    bool hasColorMatrix1 = false;
    double baselineExposure = 0.0;
    bool hasBaselineExposure = false;
    int fujiWidth = 0;
    QImage embeddedThumbnail;

    // Rotation/flip info from LibRaw/RAF metadata (0=none, 3=180, 5=90CCW, 6=90CW, negative=mirrored)
    int flip = 0;
    bool hasFlip = false;

    // FujiCurve tone curve data (65536 entries of 16-bit values)
    std::vector<unsigned short> curve;
    bool hasCurve = false;

    // Export FujiCurve as CSV LUT file
    bool exportCurveToCsv(const QString &filePath) const;
    // Export as 3DL LUT file (for color grading software)
    bool exportCurveTo3dl(const QString &filePath) const;
};

class SuperCCDProcessor
{
public:
    static bool extractEmbeddedThumbnail(const QString &inputPath,
                                         QImage &thumbnail,
                                         QString *error = nullptr);
    static bool readMetadata(const QString &inputPath,
                             SuperCCDMetadata &metadata,
                             QString *error = nullptr);
    static bool copyExifMetadata(const QString &inputPath,
                                 const QString &outputPath,
                                 QString *error = nullptr);

    // FinePix F200EXR raw dumps (DSCFnnnn.RAW from the patched firmware). They
    // are plain Bayer files and go through their own decode path.
    // Also true for RAFs in the S200EXR format, such as those exported from
    // F200EXR dumps, which open again as the dumps they came from.
    static bool isF200ExrRaw(const QString &inputPath);
    // Only the .RAW dumps themselves (what Export RAF works on).
    static bool isF200ExrDump(const QString &inputPath);

    // Wraps an F200EXR raw dump as a FinePix S200EXR RAF, with EXIF and preview
    // from the camera JPEG of the same shot.
    bool exportRaf(const QString &inputPath,
                   const QString &outputPath,
                   QString &error);

    bool process(const QString &inputPath,
                 const QString &outputPath,
                 const ConversionSettings &settings,
                 QString &error);

    // Merges and demosaics to a linear float scene. The result holds the full
    // S + R range and does not depend on any develop setting.
    bool renderScene(const QString &inputPath,
                     const ConversionSettings &settings,
                     superccd::SceneImagePtr &scene,
                     QString &error);

    // Which controls do something for a file, so the window can disable the rest.
    struct ControlRelevance {
        bool transition = true;      // S->R merge (S3/S5 Pro) or EXR DR highlight merge
        bool rNoiseReduction = true; // Noise reduction of the R photosites (S3/S5 Pro)
        bool previewMethod = true;   // Reconstruction / AMaZE choice (S3/S5 Pro)
        bool planeExport = true;     // S and R plane images (S3/S5 Pro)
        bool sensorDefects = false;  // Dead pixel removal and map (F200EXR)
        // The renderer's rebuild of saturated highlights. F200EXR files rebuild
        // them in the develop, from the raw photosites, so it has nothing to do.
        bool highlightReconstruction = true;
    };
    // For an F200EXR file this loads the shot (cached) to know its merge mode.
    ControlRelevance controlRelevance(const QString &inputPath, const ConversionSettings &settings);

    // F200EXR sensor defects, kept per camera body (see F200ExrRaw.h).
    // Marks the defective photosite nearest to a point of the scene last
    // rendered for inputPath (x, y in its pixels, as rotated by settings).
    // False, with the reason in message, when nothing stands out there.
    bool markSensorDefect(const QString &inputPath,
                          const ConversionSettings &settings,
                          double x,
                          double y,
                          QString &message);
    // Adds to each camera's map the photosites that read high in at least three
    // of the given files and in a fifth of that camera's files among them.
    bool learnSensorDefects(const QStringList &paths, QString &message);
    bool clearSensorDefects(const QString &inputPath, QString &message);
    // Photosites in the saved map of the file's camera; -1 for other files.
    int sensorDefectCount(const QString &inputPath);

private:
    struct CfaPreviewCache {
        QString inputPath;
        QDateTime lastModifiedUtc;
        qint64 fileSize = -1;
        bool valid = false;
        std::vector<uint16_t> sCfa;
        std::vector<uint16_t> rCfa;
        std::vector<uint8_t> sChannels;
        std::vector<uint8_t> rChannels;
        std::vector<uint8_t> channels;
        std::vector<float> projectedR;  // R resampled onto the S photosites
        std::vector<float> denoisedR;   // projectedR after noise reduction
        double denoisedStrength = 0.0;
        superccd::SrMergeParams denoisedParams;
        superccd::SrCalibration calibration;
        double nominalWhite = 15872.0;
        int width = 0;
        int height = 0;
        int bitDepth = 0;
        SuperCCDMetadata metadata;
    };

    bool ensure6MPCache(const QString &inputPath,
                        CfaPreviewCache &cache,
                        QString &error);

    superccd::SrMergeStats mergeCached(const ConversionSettings &settings,
                                       std::vector<float> &merged);

    bool readRaw(const QString &inputPath,
                 bool output12MP,
                 std::vector<uint16_t> &rawData,
                 int &width,
                 int &height,
                 int &bitDepth,
                 SuperCCDMetadata &metadata,
                 QString &error);

    bool readProcessedRgb(const QString &inputPath,
                          std::vector<uint16_t> &rgbData,
                          int &width,
                          int &height,
                          int &bitDepth,
                          SuperCCDMetadata &metadata,
                          QString &error);

    bool readLinearPlaneRgb(const QString &inputPath,
                            int planeChannel,
                            std::vector<uint16_t> &rgbData,
                            int &width,
                            int &height,
                            int &bitDepth,
                            SuperCCDMetadata &metadata,
                            QString &error);

    bool readNativeRawPartitionRgb(const QString &inputPath,
                                   int partitionMode,
                                   int partitionClass,
                                   std::vector<uint16_t> &rgbData,
                                   int &width,
                                   int &height,
                                   int &bitDepth,
                                   SuperCCDMetadata &metadata,
                                   QString &error);

    bool readNativeVerticalPairRgb(const QString &inputPath,
                                   bool brighterSample,
                                   int columnParity,
                                   std::vector<uint16_t> &rgbData,
                                   int &width,
                                   int &height,
                                   int &bitDepth,
                                   SuperCCDMetadata &metadata,
                                   QString &error);

    bool readNativeSameColorPairRgb(const QString &inputPath,
                                    int dx,
                                    int dy,
                                    bool brighterSample,
                                    std::vector<uint16_t> &rgbData,
                                    int &width,
                                    int &height,
                                    int &bitDepth,
                                    SuperCCDMetadata &metadata,
                                    QString &error);

    bool readSelectedShotCfa(const QString &inputPath,
                             int shotSelect,
                             bool output12MP,
                             std::vector<uint16_t> &cfaData,
                             int &width,
                             int &height,
                             int &bitDepth,
                             SuperCCDMetadata &metadata,
                             std::vector<uint8_t> *channelMap,
                             QString &error);

    bool reconstructSuperCCD(const std::vector<uint16_t> &rawData,
                             int width,
                             int height,
                             bool output12MP,
                             std::vector<uint16_t> &outputData,
                             int &outWidth,
                             int &outHeight,
                             QString &error);

    // The developed scene before outlier correction, noise reduction and
    // rotation, so that changing only those settings skips the develop. Keep
    // sameBaseScene in SuperCCDProcessor.cpp in step with ConversionSettings.
    struct BaseSceneCache {
        QString path;
        QDateTime modified;
        qint64 size = -1;
        ConversionSettings settings;
        int defectMapRevision = 0;
        std::shared_ptr<const superccd::SceneImage> scene;
    };

    bool renderBaseScene(const QString &inputPath,
                         const ConversionSettings &settings,
                         std::shared_ptr<superccd::SceneImage> &scene,
                         QString &error);
    bool ensureF200Capture(const QString &inputPath, QString &error);
    bool renderF200BaseScene(const QString &inputPath,
                             const ConversionSettings &settings,
                             std::shared_ptr<superccd::SceneImage> &scene,
                             QString &error);
    bool processF200(const QString &inputPath,
                     const QString &outputPath,
                     const ConversionSettings &settings,
                     QString &error);

    CfaPreviewCache m_cfaPreviewCache;
    std::shared_ptr<superccd::f200exr::Capture> m_f200Capture;
    BaseSceneCache m_baseScene;
    int m_defectMapRevision = 0; // Bumped when a defect map changes
};

#endif // SUPERCCDPROCESSOR_H
