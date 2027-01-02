#pragma once

#include "Astro.hpp"
#include "LiveStacker.hpp"

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QMap>
#include <QString>

/**
 * Per-frame sky analysis for an external decision maker (a Claude session driving the telescope through the control server).
 * The monitor never moves the telescope. For every snapshot it measures focus, transparency against the current target's stack,
 * per-tile star coverage (clouds and trees take bites out of the field), sky background and gradient (moon glow, twilight), and the
 * sun/moon/target geometry, adds the frame to the target's live stack, and returns one JSON record with a suggested verdict.
 *
 * Trees and other fixed obstructions are told apart from cloud by evidence, not by the verdict alone: an opaque obstruction makes the sky darker than the
 * clear-sky baseline while cloud lit from below makes it brighter; a pointing at or below the known horizon profile is expected to be blocked; a direction that has
 * been bad on every visit and never good is an obstruction, one that has been good before is cloud. The record carries "cause" (obstruction | cloud | unknown) with
 * "cause_reasons". Only frames attributed to an obstruction count as "bad" in the persistent map of 10-degree azimuth x 5-degree altitude bins (sky_map.json);
 * cloud and unattributed frames are counted separately and never create an obstruction. The map cannot hold an obstruction above 60 degrees (nothing there is a tree line).
 */
class SkyMonitor {
public:
    SkyMonitor();

    void setSite(const Astro::Site& site) { m_site = site; }
    Astro::Site site() const { return m_site; }
    void setBlackLevel(double adu) { m_blackLevel = adu; }
    void setAutoStack(bool on) { m_autoStack = on; }
    void setKeepReference(bool on) { m_keepReference = on; }   // offline restacks: frames that will not register are skipped, the stack is never replaced
    void setMinTransparency(double t) { m_minTransparency = t; }
    /// While the mount is not aligned its RA/Dec mean nothing. A plate solve gives the true pointing (used for 30 minutes); without one the frame is scored "no_pointing".
    void setMountAligned(bool aligned) { m_mountAligned = aligned; }
    void setSolvedPointing(double raRad, double decRad, const QDateTime& when) { m_fixRa = raRad; m_fixDec = decRad; m_fixAt = when; }
    QJsonObject settings() const;

    /// Choose the stack frames are added to. A saved stack with the same name is resumed. Negative ra/dec leave the position unknown.
    QJsonObject setTarget(const QString& name, double raHours, double decDeg, bool reset);
    QString targetName() const { return m_target; }
    bool targetKnown() const { return m_targetKnown; }
    Astro::Equatorial targetPos() const { return m_targetPos; }
    LiveStacker& stacker() { return m_stack; }
    QJsonObject stackSummary() const;
    QString stackDirectory() const;
    QString framesDirectory() const;                       // where this target's snapshot FITS are written: <data>/frames/<target> (a mosaic's tiles share <data>/frames/<mosaic>), created on demand
    void archiveStack(const QString& tag = QString());      // save the stack and move it aside (stacks/<target>[_<tag>]_<UTC>) so a replacement stack does not overwrite it
    bool saveStack();
    /// Gaia colour calibration of the current stack (LiveStacker::calibrateColour) from its reference pointing, else the target position. Unless forced, only when due.
    QJsonObject calibrateColour(bool force);

    /// Analyse one snapshot (raw 16-bit FITS bytes) taken at the mount position (ra, dec in radians).
    /// analysed: the frame already through analyseFrame (the backend does that to stamp FILTDTCT), saving a second pass
    QJsonObject process(const QByteArray& fits, double exposureS, int iso, double raRad, double decRad, const QDateTime& utc, const SkyFrame* analysed = nullptr);

    /// Moon glow reference for a bright target with no moonless history: frames of blank sky 2 deg away (the run's glow hop). Their median sky rate is the sky as it is
    /// now without the target's own glare; the target's frames just before (targetRate) minus that is the glare, and glare + the dark baseline stands in for the
    /// target's moonless level until the reference is 90 minutes old. Files are FITS paths taken at this exposure and ISO.
    QJsonObject setGlowReference(const QString& target, const QStringList& files, double exposureS, int iso, double targetRate, const QDateTime& utc);

    /// Evidence from a deliberate twilight survey (frames pointed at the places the night will use): a clear view counts as good, a blocked one as an obstruction.
    void noteSurvey(double az, double alt, bool obstructed, const QDateTime& utc) { noteSkyMap(az, alt, obstructed ? Kind::Obstruction : Kind::Good, utc); }

    /// Sky background of a CLEAR frame taken in the dark, by direction: a bin much brighter than the others is glare (a neighbour's security light, a street lamp), not cloud.
    void noteGlare(double az, double alt, double excessOverDark, const QDateTime& utc);
    // a sky reading from the run's dark-sky check (moonless, Sun below -18: the caller's test): the excess over the dark baseline goes to the glare map
    // as noteGlare would record it from an imaging frame; NaN (nothing recorded) for exposures under 8 s or before there is a dark baseline at this ISO
    double noteSkyRate(double az, double alt, double skyRateAduPerS, double exposureS, int iso, const QDateTime& utc);

    QJsonObject obstructionMap() const;

private:
    enum class Kind { Good, Obstruction, Cloud, Unknown };
    void noteSkyMap(double az, double alt, Kind kind, const QDateTime& utc);
    void loadHorizon();
    double horizonAlt(double az) const;                // minimum usable altitude at this azimuth from the horizon file (0 when there is none)
    /// Decide why a frame that is not good is not good: a fixed obstruction (tree line, building) or cloud. Appends the evidence to `why`.
    QString classifyBad(double az, double alt, double excess, bool dark, bool haveDark, QStringList* why) const;
    void loadSkyMap();
    void saveSkyMap() const;
    static QString mapKey(double az, double alt);

    Astro::Site m_site;
    double m_blackLevel = 4985.0;
    bool m_autoStack = true;
    double m_minTransparency = 0.5;
    bool m_mountAligned = true;
    double m_fixRa = 0, m_fixDec = 0; QDateTime m_fixAt;   // latest plate-solved pointing
    // each target's own moonless sky ("<stack dir name>|iso800" -> the last 15 rates): the one dark baseline is the darkest patch of sky seen, and a target beside a bright
    // star (the Horsehead by Alnitak, 160 ADU/s against a baseline of about 10) reads far above it with no Moon at all, so moon glow is judged against the target's own sky
    QMap<QString, QList<double>> m_targetDark;
    // a typical moonless sky at this ISO: the median of the targets' own moonless levels (each its lower quartile), once 3 targets have one; else the darkest-ever baseline.
    // The darkest-ever rate (9.6 ADU/s at ISO 800) is far below most targets' moonless skies here (35-160), so measured against it every moonlit frame failed:
    // 625 good frames (140 stars each) of M63, M101, M44, M1, NGC 4565 and M3 on 2026-12-31, 01:00-05:00
    double typicalDarkRate(const QString& isoKey) const;
    static constexpr int kTargetDarkMin = 5, kTargetDarkKeep = 15;
    struct GlowRef { QString key; double own = 0; QDateTime at; };
    GlowRef m_glowRef;                                        // the latest glow hop's stand-in moonless level, for one target and ISO
    static constexpr int kGlowRefMaxAgeS = 90 * 60;
    static constexpr double kTargetGlow = 1.0;               // moonlight that doubles the target's own sky; up to that the stack's weighting copes (28 Dec Horsehead: +25-50%, a clean stack)
    QMap<QString, QList<double>> m_darkRecent;                // the last 5 dark-sky rates (exposures of 8 s or more) per ISO, for a baseline that one frame cannot move
    double m_refHfr = 0; int m_refStars = 0;                  // HFR and round-star count of the frame that seeded the current stack (0 when the stack was loaded from disk)
    int m_regFailRun = 0;                                   // consecutive frames with many round stars that could not register to the stack (reset by any frame that registers)
    bool m_keepReference = false;
    qint64 m_pictureMs = 0;                                 // last time the picture of the sky was written
    QString m_target = "auto";
    bool m_targetKnown = false;
    Astro::Equatorial m_targetPos;
    LiveStacker m_stack;
    int m_sinceSave = 0, m_mapDirty = 0;
    int m_colourTried = 0;                     // stack size at the last colour calibration attempt
    QList<double> m_recentSky; QString m_recentSkyKey;   // the last frames' sky rates (target and ISO in the key), for the light-on check
    int m_filterSwitchRun = 0;                 // good frames in a row whose stars say another filter than the stack's
    static constexpr int kFilterSwitchFrames = 3;
    QMap<QString, double> m_darkRate;          // "iso800" -> lowest (sky ADU per second) seen in dark conditions
    QJsonObject m_skyMap;                      // "az_alt" -> {good, bad (obstruction only), cloud, unk, good_dates[], bad_dates[], cloud_dates[]}
    QList<QPair<double, double>> m_horizon;    // [az, min alt] from the horizon file
};
