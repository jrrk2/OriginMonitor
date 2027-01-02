#include "SkyMonitor.hpp"
#include "GlareMap.hpp"
#include <cmath>

#include <QRegularExpression>
#include <QTimeZone>
#include "FocusAnalyzer.hpp"
#include "DataDir.hpp"
#include "Image16.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>
#include <cmath>

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kMaxObstructionAlt = 60;       // a bin whose lower edge is above this cannot be a tree line or building
QString baseDir() { return originDataDir(); }
// a FITS header string card ("FILTER  = 'Nebula  '"), empty when absent
QString fitsHeaderString(const QByteArray& d, const char* key)
{
    const int n = std::min<int>(d.size(), 2880 * 6);
    for (int i = 0; i + 80 <= n; i += 80) {
        const QByteArray card = d.mid(i, 80);
        if (card.startsWith("END ")) break;
        if (card.left(8).trimmed() == key && card[8] == '=') { const int a = card.indexOf('\'', 10), b = a < 0 ? -1 : card.indexOf('\'', a + 1); return b > a ? QString::fromLatin1(card.mid(a + 1, b - a - 1)).trimmed() : QString(); }
    }
    return QString();
}
QString safeName(const QString& s) { QString o = s; for (QChar& c : o) if (!c.isLetterOrNumber() && c != '-' && c != '_') c = '_'; return o.isEmpty() ? "target" : o; }
}

SkyMonitor::SkyMonitor() { loadSkyMap(); loadHorizon(); }

void SkyMonitor::loadHorizon()
{
    QString file = qEnvironmentVariable("ORIGIN_HORIZON");
    if (file.isEmpty()) for (const QString& c : {QString("tools/horizon.json"), QCoreApplication::applicationDirPath() + "/tools/horizon.json", QCoreApplication::applicationDirPath() + "/../tools/horizon.json",
                                               QCoreApplication::applicationDirPath() + "/../../tools/horizon.json", QCoreApplication::applicationDirPath() + "/../../../tools/horizon.json"})
        if (QFileInfo::exists(c)) { file = c; break; }
    QFile f(file);
    if (file.isEmpty() || !f.open(QIODevice::ReadOnly)) return;
    for (const QJsonValue& v : QJsonDocument::fromJson(f.readAll()).object()["points"].toArray()) m_horizon.append({v.toArray().at(0).toDouble(), v.toArray().at(1).toDouble()});
    std::sort(m_horizon.begin(), m_horizon.end());
}

double SkyMonitor::horizonAlt(double az) const
{
    if (m_horizon.isEmpty()) return 0;
    az = std::fmod(az, 360.0); if (az < 0) az += 360.0;
    QList<QPair<double, double>> p;
    for (const auto& q : m_horizon) p.append({q.first - 360, q.second});
    p += m_horizon;
    for (const auto& q : m_horizon) p.append({q.first + 360, q.second});
    for (int i = 0; i + 1 < p.size(); ++i)
        if (az >= p[i].first && az <= p[i + 1].first) { const double d = p[i + 1].first - p[i].first; return d > 0 ? p[i].second + (p[i + 1].second - p[i].second) * (az - p[i].first) / d : p[i].second; }
    return p.first().second;
}

QString SkyMonitor::classifyBad(double az, double alt, double excess, bool dark, bool haveDark, QStringList* why) const
{
    int obs = 0, cld = 0;
    const double hz = horizonAlt(az);
    if (hz > 0 && alt < hz + 1.0) { obs += 2; *why << QString("pointing alt %1 is at or below the horizon profile (%2 at az %3)").arg(alt, 0, 'f', 0).arg(hz, 0, 'f', 0).arg(az, 0, 'f', 0); }
    if (dark && haveDark) {
        if (excess < -0.3) { obs += 2; *why << QString("sky %1% darker than the clear-sky baseline: something opaque blocks the light").arg(int(-excess * 100)); }
        else if (excess > 0.3) { cld += 2; *why << QString("sky %1% brighter than the clear-sky baseline: cloud lit from below").arg(int(excess * 100)); }
    }
    const QJsonObject bin = m_skyMap[mapKey(az, alt)].toObject();
    const int good = bin["good"].toInt(), bad = bin["bad"].toInt(), badNights = bin["bad_dates"].toArray().size();
    if (good == 0 && bad >= 3 && badNights >= 2) { obs += 2; *why << QString("this direction was bad on %1 nights and never good").arg(badNights); }
    else if (good >= 5) { cld += 1; *why << QString("this direction has been clear before (%1 good frames)").arg(good); }
    if (alt > kMaxObstructionAlt) { cld += 2; *why << QString("alt %1 is too high for a tree line or building").arg(alt, 0, 'f', 0); }
    return obs >= cld + 2 ? "obstruction" : cld > obs ? "cloud" : "unknown";
}

QJsonObject SkyMonitor::settings() const
{
    return QJsonObject{{"lat_deg", m_site.latDeg}, {"lon_deg", m_site.lonDeg}, {"black_level", m_blackLevel}, {"auto_stack", m_autoStack},
                       {"min_transparency", m_minTransparency}, {"target", m_target}};
}

QString SkyMonitor::stackDirectory() const { return baseDir() + "/stacks/" + safeName(m_target); }
// a mosaic tile's target is "<mosaic name> i,j" (HeadlessMain cmdMosaic): all tiles of a mosaic share the mosaic's folder
QString SkyMonitor::framesDirectory() const
{
    QString t = m_target; t.remove(QRegularExpression(" \\d+,\\d+$"));
    const QString d = baseDir() + "/frames/" + safeName(t); QDir().mkpath(d); return d;
}

QJsonObject SkyMonitor::setTarget(const QString& name, double raHours, double decDeg, bool reset)
{
    if (m_stack.frames() > 0) saveStack();
    m_target = name.isEmpty() ? "auto" : name;
    m_targetKnown = raHours >= 0 && raHours < 24 && decDeg >= -90 && decDeg <= 90;
    if (m_targetKnown) m_targetPos = {raHours, decDeg};
    m_stack.reset(); m_sinceSave = 0; m_colourTried = 0; m_filterSwitchRun = 0; m_refHfr = 0; m_refStars = 0; m_regFailRun = 0;
    bool resumed = false;
    if (!reset) resumed = m_stack.load(stackDirectory());
    QJsonObject o{{"ok", true}, {"target", m_target}, {"resumed", resumed}, {"stack", m_stack.summary()}};
    return o;
}

void SkyMonitor::archiveStack(const QString& tag)
{
    if (m_stack.frames() <= 0) return;
    saveStack();
    const QString dir = stackDirectory();
    QDir().rename(dir, dir + (tag.isEmpty() ? QString() : "_" + safeName(tag)) + "_" + QDateTime::currentDateTimeUtc().toString("yyyyMMdd_HHmmss"));
}

bool SkyMonitor::saveStack()
{
    if (m_stack.frames() <= 0) return false;
    calibrateColour(false);
    return m_stack.save(stackDirectory());
}

// Gaia colour calibration of the stack once it has 10 frames, again each time it has doubled since (the stars' colours are measured in the stack, so they
// sharpen as it grows); a failed attempt is not repeated until the stack has doubled since it, so a missing catalogue costs one try per doubling.
QJsonObject SkyMonitor::calibrateColour(bool force)
{
    const int n = m_stack.frames();
    const int last = std::max(m_stack.colourFrames(), m_colourTried);
    if (!force && (n < 10 || (last > 0 && n < 2 * last))) return QJsonObject{{"ok", false}, {"reason", "not due"}};
    double ra = 0, dec = 0;
    if (m_stack.hasPointing()) { ra = m_stack.pointingRa(); dec = m_stack.pointingDec(); }
    else if (m_targetKnown) { ra = m_targetPos.raHours * 15.0; dec = m_targetPos.decDeg; }
    else return QJsonObject{{"ok", false}, {"reason", "pointing unknown"}};
    m_colourTried = n;
    return m_stack.calibrateColour(ra, dec);
}

QJsonObject SkyMonitor::stackSummary() const
{
    QJsonObject o = m_stack.summary();
    o["target"] = m_target; o["directory"] = stackDirectory();
    return o;
}

QString SkyMonitor::mapKey(double az, double alt) { return QString("%1_%2").arg(int(std::floor(az / 10.0)) * 10).arg(int(std::floor(alt / 5.0)) * 5); }

QJsonObject SkyMonitor::setGlowReference(const QString& target, const QStringList& files, double exposureS, int iso, double targetRate, const QDateTime& utc)
{
    const QString isoKey = QString("iso%1").arg(iso);
    if (!m_darkRate.contains(isoKey) || !(m_darkRate[isoKey] > 0)) return {{"ok", false}, {"error", "no dark baseline at " + isoKey}};
    if (!(exposureS > 0) || !(targetRate > 0)) return {{"ok", false}, {"error", "exposure and target_rate must be positive"}};
    QList<double> rates; QJsonArray each;
    for (const QString& p : files) {
        QFile f(p); if (!f.open(QIODevice::ReadOnly)) { each.append(QJsonObject{{"file", p}, {"error", "unreadable"}}); continue; }
        const SkyFrame F = analyseFrame(f.readAll());
        if (!F.valid) { each.append(QJsonObject{{"file", p}, {"error", "not a frame"}}); continue; }
        const double r = std::max(0.0, F.background - m_blackLevel) / exposureS;
        rates << r; each.append(QJsonObject{{"file", p}, {"sky_rate", r}, {"stars", int(F.stars.size())}});
    }
    if (rates.size() < 3) return {{"ok", false}, {"error", QString("%1 usable frames of %2; 3 needed").arg(rates.size()).arg(files.size())}, {"frames", each}};
    // the median: one offset can land on something bright (2 deg west of the Horsehead is Alnilam); for an even count the mean of the middle two
    std::sort(rates.begin(), rates.end());
    const int n = rates.size(); const double sky = n % 2 ? rates[n / 2] : 0.5 * (rates[n / 2 - 1] + rates[n / 2]);
    const double glare = std::max(0.0, targetRate - sky), own = glare + typicalDarkRate(isoKey);   // the target's own light on top of a typical moonless sky, not the darkest ever
    m_glowRef = {safeName(target) + "|" + isoKey, own, utc};
    return {{"ok", true}, {"target", target}, {"iso", iso}, {"offset_sky_rate", sky}, {"target_rate", targetRate}, {"glare_rate", glare}, {"dark_rate", m_darkRate[isoKey]},
            {"typical_dark_rate", typicalDarkRate(isoKey)}, {"stand_in_moonless_rate", own}, {"frames", each}};
}

double SkyMonitor::typicalDarkRate(const QString& isoKey) const
{
    QList<double> q;
    for (auto it = m_targetDark.begin(); it != m_targetDark.end(); ++it)
        if (it.key().endsWith("|" + isoKey) && it.value().size() >= kTargetDarkMin) { QList<double> s = it.value(); std::sort(s.begin(), s.end()); q << s[s.size() / 4]; }
    if (q.size() < 3) return m_darkRate.value(isoKey);
    std::sort(q.begin(), q.end());
    return q.size() % 2 ? q[q.size() / 2] : 0.5 * (q[q.size() / 2 - 1] + q[q.size() / 2]);
}

void SkyMonitor::loadSkyMap()
{
    QFile f(baseDir() + "/sky_map.json");
    if (!f.open(QIODevice::ReadOnly)) return;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    m_skyMap = o["bins"].toObject();
    const QJsonObject d = o["dark_rate"].toObject();
    for (auto it = d.begin(); it != d.end(); ++it) m_darkRate[it.key()] = it.value().toDouble();
    const QJsonObject td = o["target_dark"].toObject();
    for (auto it = td.begin(); it != td.end(); ++it) { QList<double> v; for (const QJsonValue& x : it.value().toArray()) if (x.toDouble() > 0) v << x.toDouble(); if (!v.isEmpty()) m_targetDark[it.key()] = v; }
}

void SkyMonitor::saveSkyMap() const
{
    QDir().mkpath(baseDir());
    QJsonObject d; for (auto it = m_darkRate.begin(); it != m_darkRate.end(); ++it) d[it.key()] = it.value();
    QJsonObject td; for (auto it = m_targetDark.begin(); it != m_targetDark.end(); ++it) { QJsonArray a; for (double x : it.value()) a.append(x); td[it.key()] = a; }
    QFile f(baseDir() + "/sky_map.json");
    if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(QJsonObject{{"bins", m_skyMap}, {"dark_rate", d}, {"target_dark", td}}).toJson(QJsonDocument::Indented));
}

void SkyMonitor::noteSkyMap(double az, double alt, Kind kind, const QDateTime& utc)
{
    if (alt < 0) return;
    const QString key = mapKey(az, alt);
    QJsonObject b = m_skyMap[key].toObject();
    const char* count = kind == Kind::Good ? "good" : kind == Kind::Obstruction ? "bad" : kind == Kind::Cloud ? "cloud" : "unk";
    b[count] = b[count].toInt() + 1;
    if (kind != Kind::Unknown) {
        const QString field = kind == Kind::Good ? "good_dates" : kind == Kind::Obstruction ? "bad_dates" : "cloud_dates", day = utc.date().toString(Qt::ISODate);
        QJsonArray dates = b[field].toArray();
        bool have = false; for (const auto& v : dates) if (v.toString() == day) have = true;
        if (!have) { dates.append(day); while (dates.size() > 30) dates.removeFirst(); }
        b[field] = dates;
    }
    m_skyMap[key] = b;
    if (++m_mapDirty >= 20) { saveSkyMap(); m_mapDirty = 0; }
}

void SkyMonitor::noteGlare(double az, double alt, double excess, const QDateTime& utc)
{
    if (alt < 0) return;
    const QString key = mapKey(az, alt);
    QJsonObject b = m_skyMap[key].toObject();
    b["ex_sum"] = b["ex_sum"].toDouble() + excess; b["ex_n"] = b["ex_n"].toInt() + 1;
    const QString day = utc.date().toString(Qt::ISODate); QJsonArray dates = b["ex_dates"].toArray();
    bool have = false; for (const auto& v : dates) if (v.toString() == day) have = true;
    if (!have) { dates.append(day); while (dates.size() > 30) dates.removeFirst(); }
    b["ex_dates"] = dates;
    // per night as well (Glare::map: a bin is glare only when it read bright on two nights); the oldest nights go after 30, their readings stay in ex_sum/ex_n
    QJsonObject nights = b["ex_nights"].toObject(); QJsonArray a = nights[day].toArray();
    nights[day] = QJsonArray{a.at(0).toDouble() + excess, a.at(1).toInt() + 1};
    while (nights.size() > 30) nights.remove(nights.begin().key());              // keys are ISO dates: the first is the oldest
    b["ex_nights"] = nights;
    m_skyMap[key] = b;
    if (++m_mapDirty >= 20) { saveSkyMap(); m_mapDirty = 0; }
}

double SkyMonitor::noteSkyRate(double az, double alt, double rate, double exposureS, int iso, const QDateTime& utc)
{
    const QString isoKey = QString("iso%1").arg(iso);
    if (exposureS < 8.0 || !(rate > 0) || !m_darkRate.contains(isoKey) || !(m_darkRate[isoKey] > 0)) return std::nan("");
    const double excess = rate / m_darkRate[isoKey] - 1.0;
    noteGlare(az, alt, excess, utc); saveSkyMap(); m_mapDirty = 0;
    return excess;
}

QJsonObject SkyMonitor::obstructionMap() const
{
    // glare: bins whose clear, moonless sky is far above the typical bin on two nights or more (Glare::map); candidates (bright on one night) listed apart
    QJsonArray glare, glareCandidates;
    {
        const Glare::Map gm = Glare::map(m_skyMap);
        for (const Glare::Bin& g : gm.bins) {
            const QJsonObject e{{"bin", g.key}, {"mean_excess", std::round(g.mean * 100) / 100}, {"frames", g.frames}, {"bright_nights", g.brightNights}, {"normal_nights", g.normalNights},
                                {"median_excess", std::round(gm.median * 100) / 100}};
            if (g.glare) glare.append(e); else if (g.brightNights > 0) glareCandidates.append(e);
        }
    }
    // A bin is an obstruction when frames attributed to an obstruction were seen on at least two different nights and no good frame was ever seen there.
    // Cloud frames are listed separately and never count; a candidate above 60 degrees is implausible and listed apart (nothing there is a tree line).
    QJsonArray suspect, mixed, implausible, profile;
    for (auto it = m_skyMap.begin(); it != m_skyMap.end(); ++it) {
        const QJsonObject b = it.value().toObject();
        const int good = b["good"].toInt(), bad = b["bad"].toInt(), badNights = b["bad_dates"].toArray().size();
        const QStringList p = it.key().split('_'); const int az = p.value(0).toInt(), alt = p.value(1).toInt();
        QJsonObject e{{"bin", it.key()}, {"good", good}, {"bad", bad}, {"bad_nights", badNights}, {"good_nights", b["good_dates"].toArray().size()},
                      {"cloud", b["cloud"].toInt()}, {"cloud_nights", b["cloud_dates"].toArray().size()}, {"unattributed", b["unk"].toInt()}};
        if (good == 0 && bad >= 3 && badNights >= 2) {
            if (alt >= kMaxObstructionAlt) implausible.append(e);
            else { suspect.append(e); profile.append(QJsonObject{{"az", az}, {"obstructed_up_to_alt", alt + 5}, {"horizon_file_alt", std::round(horizonAlt(az + 5))}}); }
        } else if (bad > 0 || b["cloud"].toInt() > 0) mixed.append(e);
    }
    return QJsonObject{{"ok", true}, {"likely_obstructed", suspect}, {"obstruction_profile", profile}, {"sometimes_bad", mixed}, {"implausible", implausible}, {"glare_bins", glare}, {"glare_candidates", glareCandidates}, {"bins_total", m_skyMap.size()}};
}

// A picture of the frame for the eye (checking for trees, roofs and cloud): half-resolution colour binned again 2x2, black level removed, R and B scaled to the green
// median, asinh stretch to the 99.5th percentile. No background removal, so gradients and silhouettes stay visible. Written at most every 15 s, atomically.
static QString writePicture(const SkyFrame& F, double black, const QDateTime& utc, qint64* lastMs)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs - *lastMs < 15000 || F.width < 8 || F.height < 8 || F.g.size() < size_t(F.width) * F.height) return QString();
    *lastMs = nowMs;
    const int w = F.width / 2, h = F.height / 2;
    std::vector<float> ch[3]; const std::vector<float>* src[3] = {&F.r, &F.g, &F.b};
    for (int c = 0; c < 3; ++c) { ch[c].resize(size_t(w) * h); for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const size_t i = size_t(2 * y) * F.width + 2 * x; const std::vector<float>& v = *src[c];
        ch[c][size_t(y) * w + x] = std::max(0.f, 0.25f * (v[i] + v[i + 1] + v[i + F.width] + v[i + F.width + 1]) - float(black)); } }
    auto med = [](std::vector<float> v) { if (v.empty()) return 0.f; std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
    std::vector<float> sub[3]; for (int c = 0; c < 3; ++c) for (size_t i = 0; i < ch[c].size(); i += 11) sub[c].push_back(ch[c][i]);
    const float mg = med(sub[1]), gain[3] = {mg > 0 && med(sub[0]) > 0 ? mg / med(sub[0]) : 1.f, 1.f, mg > 0 && med(sub[2]) > 0 ? mg / med(sub[2]) : 1.f};
    std::vector<float> lum; for (size_t i = 0; i < ch[1].size(); i += 7) lum.push_back(ch[1][i]);
    std::sort(lum.begin(), lum.end()); const float top = std::max(lum.empty() ? 1.f : lum[size_t(0.995 * (lum.size() - 1))], 50.f), k = 12.f, norm = std::asinh(k);
    Image16 img = Image16::make(w, h);
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) for (int c = 0; c < 3; ++c) {
        const float v = std::clamp(ch[c][size_t(y) * w + x] * gain[c] / top, 0.f, 1.f);
        img.row(y)[x * 3 + c] = quint16(std::clamp(std::asinh(k * v) / norm, 0.f, 1.f) * 65535.f);
    }
    const QString dir = originDataDir() + "/previews"; QDir().mkpath(dir);
    const QString path = dir + "/last_frame.png", tmp = path + ".tmp";
    if (!img.savePng(tmp)) return QString();
    QFile::remove(path); QFile::rename(tmp, path); (void)utc;
    return path;
}

QJsonObject SkyMonitor::process(const QByteArray& fits, double exposureS, int iso, double raRad, double decRad, const QDateTime& utc, const SkyFrame* analysed)
{
    const SkyFrame F = analysed ? *analysed : analyseFrame(fits);
    FocusResult focus = focusFromFrame(F);
    QJsonObject o = focus.toJson();
    o["time"] = utc.toString(Qt::ISODateWithMs);
    o["exposure"] = exposureS; o["iso"] = iso;
    // The filter is the one seen in the stars (FILTDTCT, or detected here for frames saved without it); FILTER, what the telescope was told, only when the stars
    // cannot tell (too few). A frame whose stars cannot tell and whose FILTER disagrees with the stack is not stacked, and does not end the stack either.
    const QString headerFilter = fitsHeaderString(fits, "FILTER");
    QString detectedFilter = fitsHeaderString(fits, "FILTDTCT");
    if (detectedFilter.isEmpty()) detectedFilter = detectFilter(F).name;
    if (detectedFilter.compare("UNKNOWN", Qt::CaseInsensitive) == 0) detectedFilter.clear();
    const QString filter = detectedFilter.isEmpty() ? headerFilter : detectedFilter;
    if (!filter.isEmpty()) o["filter"] = filter;
    if (!headerFilter.isEmpty()) o["filter_header"] = headerFilter;
    o["filter_detected"] = detectedFilter.isEmpty() ? QJsonValue() : QJsonValue(detectedFilter);
    if (!F.valid) { o["verdict"] = "unreadable"; o["reasons"] = QJsonArray{F.note}; return o; }
    // when the frame was taken: DATE-OBS (start of the exposure, UTC) if the header has it, else the analysis time
    QDateTime captured = QDateTime::fromString(fitsHeaderString(fits, "DATE-OBS"), Qt::ISODate);
    if (captured.isValid()) captured.setTimeZone(QTimeZone::UTC); else captured = utc;

    { const QString pic = writePicture(F, m_blackLevel, utc, &m_pictureMs); if (!pic.isEmpty()) { o["picture"] = pic; o["picture_time"] = utc.toString(Qt::ISODate); } }

    // --- geometry. An unaligned mount reports meaningless RA/Dec: use the plate-solved pointing when there is a recent one, else the geometry is unknown.
    QString source = "mount"; double useRa = raRad, useDec = decRad;
    if (!m_mountAligned) {
        if (m_fixAt.isValid() && m_fixAt.secsTo(utc) < 1800 && m_fixAt <= utc) { useRa = m_fixRa; useDec = m_fixDec; source = "plate_solve"; }
        else source = "unknown";
    }
    o["pointing_source"] = source;
    const Astro::Equatorial pointing{useRa * 12.0 / kPi, useDec * 180.0 / kPi};
    const Astro::AltAz aa = Astro::altAz(pointing, m_site, utc);
    const double sunAlt = Astro::altAz(Astro::sunPosition(utc), m_site, utc).alt;
    const double moonAlt = Astro::moonAltitude(m_site, utc), moonIll = Astro::moonIllumination(utc), moonSep = Astro::moonSeparationDeg(pointing, utc);
    if (source != "unknown") { o["ra_hours"] = pointing.raHours; o["dec_deg"] = pointing.decDeg; o["alt_deg"] = aa.alt; o["az_deg"] = aa.az; }
    o["sun_alt_deg"] = sunAlt; o["moon_alt_deg"] = moonAlt; o["moon_illumination"] = moonIll; o["moon_separation_deg"] = moonSep;
    o["target"] = m_target;
    double offTarget = 0;
    if (m_targetKnown) { offTarget = Astro::separationDeg(pointing, m_targetPos); o["off_target_deg"] = offTarget; }

    // --- sky level and gradient
    const double bgRate = std::max(0.0, F.background - m_blackLevel) / std::max(exposureS, 1e-6);
    const double gradient = skyGradient(F);
    o["sky_rate"] = bgRate; o["sky_gradient_sigma"] = gradient;
    o["stars_detected"] = int(F.stars.size()); o["layout_green_main_diagonal"] = F.greenOnMainDiagonal;
    const QString isoKey = QString("iso%1").arg(iso);
    const bool dark = sunAlt < -18 && moonAlt < -5;
    // The dark baseline is the lowest sky level seen, but one odd frame must not set it: a single 20 s frame at 87 ADU/s (normal 570) made every later first frame of a target read "sky 560% above
    // the dark baseline" (2026-10-13), and 4 s frames read about 5 times lower than 20 s ones. So only exposures of 8 s or more count, and the baseline moves to the median of the last 5 of them.
    if (dark && bgRate > 0 && exposureS >= 8.0) {
        QList<double>& recent = m_darkRecent[isoKey]; recent.append(bgRate); while (recent.size() > 5) recent.removeFirst();
        if (recent.size() == 5) {
            QList<double> sorted = recent; std::sort(sorted.begin(), sorted.end());
            if (!m_darkRate.contains(isoKey) || sorted[2] < m_darkRate[isoKey]) { m_darkRate[isoKey] = sorted[2]; ++m_mapDirty; }
        }
    }
    double excess = 0;
    if (m_darkRate.contains(isoKey) && m_darkRate[isoKey] > 0) { excess = bgRate / m_darkRate[isoKey] - 1.0; o["sky_excess_over_dark"] = excess; }

    // --- trailed stars: many sources but almost none round (seen 2026-10-11: the mount tracked at about half the sidereal rate for 6 minutes after a goto and the frames read "cloudy").
    // That is the mount, not the sky: say so, keep the frame out of the stack and the obstruction map, and let the supervisor re-centre instead of leaving for a backup target.
    const StreakInfo streaks = streakInfo(F);
    o["streaks"] = QJsonObject{{"elongated", streaks.elongated}, {"coherence", std::round(streaks.coherence * 100) / 100}, {"angle_deg", std::round(streaks.angleDeg)}};
    if (streaks.trailed && focus.stars <= 5 && source != "unknown") {
        o["verdict"] = "trailed"; o["cause"] = "mount";
        o["reasons"] = QJsonArray{QString("%1 elongated sources all pointing the same way (%2 deg, coherence %3) and only %4 round stars: trailed (the mount moved during the exposure)").arg(streaks.elongated).arg(streaks.angleDeg, 0, 'f', 0).arg(streaks.coherence, 0, 'f', 2).arg(focus.stars)};
        o["cause_reasons"] = QJsonArray{"trailed stars point at the mount or focus, not cloud"}; o["notes"] = QJsonArray(); o["stack"] = stackSummary();
        return o;
    }

    // --- defocus: plenty of stars but all of them big (donuts). The telescope's own autofocus after a goto can leave the focuser far off when it ran in cloud (2026-10-11: HFR 6+ px instead of
    // 2.4, the frames read "unknown" with 0 stars for an hour). A re-centring goto repeats that autofocus, which works once stars are visible.
    // either almost no star is round enough to score, or the ones that are have a radius over 5.5 px (focused: about 2.4; seen 7.3 after a failed autofocus)
    if (!streaks.trailed && F.stars.size() >= 15 && source != "unknown" && (focus.stars < 15 || (focus.valid && focus.hfrPx >= 5.5))) {
        std::vector<float> h; for (size_t i = 0; i < F.stars.size() && i < 30; ++i) h.push_back(F.stars[i].hfr);
        std::sort(h.begin(), h.end()); const float med = h[h.size() / 2];
        if (med >= 2.6f || (focus.valid && focus.hfrPx >= 5.5)) {   // half-resolution pixels: focused is about 1.2, donuts 3 to 5
            o["verdict"] = "defocused"; o["cause"] = "focus";
            o["reasons"] = QJsonArray{QString("%1 stars but the brightest have a median radius of %2 px at half resolution (focused is about 1.2): out of focus, not cloud").arg(F.stars.size()).arg(med, 0, 'f', 1)};
            o["cause_reasons"] = QJsonArray{"defocused stars point at the focuser, not cloud"}; o["notes"] = QJsonArray(); o["stack"] = stackSummary();
            return o;
        }
    }

    // --- soft focus before any reference exists: plenty of round stars, none sharp enough to seed a stack (a reference must be under 4.0 px; focused is about 2.5). The frame is not cloud and not
    // a bad reference candidate to wait out: say "defocused" so the supervisor re-centres (the telescope's autofocus) and then sweeps the focuser (seen 2026-10-13: M27, 12 frames at 4.2 px
    // read "unknown", the cloud timer counted them and the supervisor left a clear sky).
    if (!streaks.trailed && source != "unknown" && !m_stack.hasReference() && focus.valid && focus.stars >= 40 && focus.hfrPx >= 4.0) {
        o["verdict"] = "defocused"; o["cause"] = "focus";
        o["reasons"] = QJsonArray{QString("%1 round stars but HFR %2 px (focused is about 2.5; a reference must be under 4.0): soft focus, not cloud").arg(focus.stars).arg(focus.hfrPx, 0, 'f', 1)};
        o["cause_reasons"] = QJsonArray{"soft stars point at the focuser, not cloud"}; o["notes"] = QJsonArray(); o["stack"] = stackSummary();
        return o;
    }

    // --- no usable pointing (mount not aligned, no plate solve): nothing about the geometry, the stack or the obstruction map can be judged
    if (source == "unknown") {
        o["verdict"] = "no_pointing";
        o["reasons"] = QJsonArray{QString("pointing unknown: the mount is not aligned and there is no plate solve; %1 stars detected").arg(F.stars.size())};
        o["notes"] = QJsonArray(); o["stack"] = stackSummary();
        return o;
    }

    // --- registration against the target's stack and per-tile coverage
    QStringList reasons; QString verdict = "clear";
    LiveStacker::Report rep;
    QString filterNote;
    // star fluxes through different filters are not comparable (a pre-filter stack read every frame through the quad-band filter as transparency 0.2, "cloudy", 2026-10-27):
    // a stack whose reference was taken with another filter is archived (stacks/<target>_<filter>_<UTC>) and this frame may seed a new one
    if (!detectedFilter.isEmpty() && !headerFilter.isEmpty() && detectedFilter.compare(headerFilter, Qt::CaseInsensitive) != 0)
        filterNote = QString("FILTER says %1 but the stars' colour says %2: is ~/.config/origin/filter up to date?").arg(headerFilter, detectedFilter);
    // A change of filter ends the stack only after kFilterSwitchFrames good frames in a row (sharp enough to seed a stack) whose stars say the other filter: one
    // defocused or dawn frame read as the other filter archived Cepheus's 579-frame stack in the 2026-11-21 restack. Frames that disagree before that are not stacked.
    const bool filterDiffers = m_stack.hasReference() && !filter.isEmpty() && !m_stack.referenceFilter().isEmpty() && m_stack.referenceFilter().compare(filter, Qt::CaseInsensitive) != 0;
    const bool filterEvidence = filterDiffers && !detectedFilter.isEmpty() && focus.valid && focus.stars >= 25 && focus.hfrPx > 0 && focus.hfrPx < 4.0;
    if (!filterDiffers) m_filterSwitchRun = 0; else if (filterEvidence) ++m_filterSwitchRun;
    const bool filterUncertain = filterDiffers && m_filterSwitchRun < kFilterSwitchFrames;
    if (filterDiffers && !filterUncertain) {
        m_filterSwitchRun = 0;
        const QString old = m_stack.referenceFilter();
        archiveStack(old); m_stack.reset(); m_refHfr = 0; m_refStars = 0; m_regFailRun = 0;
        filterNote += (filterNote.isEmpty() ? "" : "; ") + QString("the stack was taken with filter %1, this frame with %2: archived, a new stack starts").arg(old, filter);
    }
    bool haveStack = m_stack.hasReference();
    const bool pointingOk = !m_targetKnown || offTarget < 0.5;
    if (!pointingOk) { verdict = "off_target"; reasons << QString("mount is %1 deg from the target position").arg(offTarget, 0, 'f', 2); }
    QString refNote;
    // --- a better reference: the first acceptable frame seeds the stack, but every later frame is registered and its transparency measured against that reference, and the first frames follow
    // a goto and autofocus and are often the softest. While the stack is tiny (6 frames or 150 s at most), a clearly sharper frame with as many stars replaces the reference.
    if (haveStack && pointingOk && m_refHfr > 0 && m_stack.frames() <= 6 && m_stack.summary()["total_exposure_s"].toDouble() < 150.0 && focus.valid && focus.stars >= 25 &&
        focus.hfrPx > 0 && focus.hfrPx < 0.85 * m_refHfr && focus.stars >= 0.9 * m_refStars && excess <= 2.0) {
        m_stack.reset(); m_refHfr = 0; m_refStars = 0; m_regFailRun = 0; haveStack = false;
        refNote = QString("a sharper frame (HFR %1 px) replaces the stack reference").arg(focus.hfrPx, 0, 'f', 2);
    }
    if (haveStack && pointingOk) {
        rep = m_stack.assess(F, exposureS, iso);                 // register and measure first; only frames judged usable are stacked
        QJsonObject reg{{"inliers", rep.inliers}, {"rms_px", rep.rms}, {"rotation_deg", rep.rotationDeg}, {"shift_px", rep.shiftPx}, {"matched_fraction", rep.matchedFraction},
                        {"transparency", rep.transparency}, {"raw_transparency", rep.rawTransparency}, {"stacked", rep.accepted && m_autoStack}, {"frames_in_stack", rep.frames}};
        if (!rep.reason.isEmpty()) reg["refused_because"] = rep.reason;
        QJsonArray cov; double worst = 1; int weak = 0, expAll = 0, foundAll = 0;
        for (int i = 0; i < LiveStacker::Report::kTilesX * LiveStacker::Report::kTilesY; ++i) if (rep.tileExpected[i] >= 3) { expAll += rep.tileExpected[i]; foundAll += rep.tileFound[i]; }
        // a tile is weak against the frame's own find rate, not an absolute 30%: a longer exposure than the reference cannot detect the reference's brightest (saturated) stars
        // anywhere, and 300 reference stars made every tile of a clear 17 s M1 frame look thin against a 4 s reference
        const double overall = expAll > 0 ? double(foundAll) / expAll : 1.0;
        for (int i = 0; i < LiveStacker::Report::kTilesX * LiveStacker::Report::kTilesY; ++i) {
            const double c = rep.tileExpected[i] >= 3 ? double(rep.tileFound[i]) / rep.tileExpected[i] : -1.0;
            cov.append(c);
            if (c >= 0) { worst = std::min(worst, c); if (c < 0.3 * std::min(1.0, overall / 0.9)) ++weak; }
        }
        reg["tile_coverage"] = cov; reg["tile_grid"] = QString("%1x%2 row-major from top-left of the stack frame").arg(LiveStacker::Report::kTilesX).arg(LiveStacker::Report::kTilesY);
        o["registration"] = reg;
        // Many round, sharp stars that will not register to a SMALL stack mean the reference is bad (seen 2026-10-11: a half-trailed first frame became the reference and every later
        // good frame read "cloudy"), not that the sky is cloudy. After 3 such frames the small stack is dropped and the next frame seeds a new one.
        const bool sharpSky = focus.valid && focus.stars >= 40 && focus.hfrPx > 0 && focus.hfrPx < 4.5;
        const bool noMatch = rep.inliers == 0 || rep.reason == "no star-pattern match";
        if (!noMatch) m_regFailRun = 0;     // the count is of consecutive failures: scattered ones over a long session archived a 654-frame NGC 6888 stack (restack, 2026-10-28)
        if (noMatch && sharpSky && m_keepReference) {
            verdict = "unknown"; o["cause"] = "reference";
            reasons << QString("%1 sharp stars but no match to the stack reference (kept: offline restack)").arg(focus.stars);
        } else if (noMatch && sharpSky) {
            // plenty of round, sharp stars that will not register mean a bad or stale reference, not cloud (registration is by star pattern, so thin cloud does not break it): "unknown", cause "reference",
            // which the supervisor does not count as cloud. A small stack is dropped after 3 such frames; a large one after 10, and then archived (stacks/<target>_<UTC>), not overwritten.
            const bool small = m_stack.frames() <= 10 || m_stack.summary()["total_exposure_s"].toDouble() < 300.0;
            const int limit = small ? 3 : 10;
            verdict = "unknown"; o["cause"] = "reference";
            if (++m_regFailRun >= limit) {
                if (!small) archiveStack();
                m_stack.reset(); m_refHfr = 0; m_refStars = 0; m_regFailRun = 0;
                reasons << QString("the stack reference was bad (%1 sharp stars would not register %2 times): %3, the next frame starts a new one").arg(focus.stars).arg(limit).arg(small ? "replaced" : "archived and replaced");
            } else reasons << QString("%1 sharp stars but no match to the stack reference (%2 of %3 before it is replaced)").arg(focus.stars).arg(m_regFailRun).arg(limit);
        } else if (noMatch) {
            m_regFailRun = 0;
            verdict = "cloudy"; reasons << QString("cannot register: %1 stars detected").arg(F.stars.size());
        } else if (rep.rawTransparency > 0) {
            if (rep.transparency < 0.5) { verdict = "cloudy"; reasons << QString("transparency %1").arg(rep.transparency, 0, 'f', 2); }
            else if (rep.transparency < 0.8) { verdict = "hazy"; reasons << QString("transparency %1").arg(rep.transparency, 0, 'f', 2); }
            if (weak >= 2 && verdict != "cloudy") { verdict = "patchy"; reasons << QString("%1 of 12 tiles have under 30% of their stars (cloud edge or obstruction)").arg(weak); }
        }
    } else if (!haveStack && pointingOk) {
        // First frame of a target: becomes the reference if it has enough stars and the sky is not lit by cloud. A reference seeded
        // in cloud makes every later clear frame fail to register and read as cloudy (seen 2026-10-09).
        const bool goodRef = focus.valid && focus.stars >= 25 && focus.hfrPx > 0 && focus.hfrPx < 4.0;
        if (!goodRef) {
            // a reference must be a sharp, round-star frame: a trailed or defocused one would make every later good frame fail to register
            o["registration"] = QJsonObject{{"reference_frame", false}, {"stacked", false}, {"frames_in_stack", 0}};
            verdict = "unknown"; reasons << QString("not a good reference frame (%1 round stars, HFR %2 px)").arg(focus.stars).arg(focus.hfrPx, 0, 'f', 1);
        } else if (excess > 2.0 && focus.stars < 60) {
            // the baseline is one dark value for the whole sky, learned with the Moon down: moonlight alone put a clear sky 330% above it (2026-10-21, Moon 79%, 111 round stars), and so does
            // the town's glow low in the south or a bright star beside the field (2026-12-12, Moon down: the Horsehead beside Alnitak 16-18x over it with 60-100 sharp stars, M41, M46, M47,
            // M50 with 150, IC 443 with 150, all refused as "cloudy" while the sky was clear). Only a star-poor frame is cloud, Moon up or not.
            o["registration"] = QJsonObject{{"reference_frame", false}, {"stacked", false}, {"frames_in_stack", 0}};
            verdict = "cloudy"; reasons << QString("sky %1% above the dark baseline: not used as the stack reference").arg(int(excess * 100));
        } else {
            rep = m_autoStack ? m_stack.add(F, exposureS, m_minTransparency, iso, filter, captured) : LiveStacker::Report();
            if (rep.accepted && rep.frames == 1) {
                m_refHfr = focus.hfrPx; m_refStars = focus.stars;
                if (source != "unknown") m_stack.setPointing(pointing.raHours * 15.0, pointing.decDeg);   // where calibrateColour starts its Gaia match
            }
            o["registration"] = QJsonObject{{"reference_frame", rep.accepted}, {"stacked", rep.accepted}, {"frames_in_stack", rep.frames}};
            if (!rep.accepted && m_autoStack) { verdict = F.stars.size() < 12 ? "cloudy" : "unknown"; reasons << rep.reason; }
            if (F.stars.size() < 25) { verdict = "cloudy"; reasons << QString("only %1 stars detected").arg(F.stars.size()); }
        }
    }

    // A light switched on near the telescope (a neighbour's security light, PIR-triggered for a minute; car headlights): the sky jumps well above the last few
    // frames' level, with its own colour and gradient, and stacked it leaves bands (M92 18:04, 2026-11-23: six frames 9-21% up overall, 35% in green). Judged
    // against the median of the last 15 frames of this target at this ISO, so the slow drift of the Moon, twilight or the town's glow is followed, and a light
    // that stays on becomes the new level within a few frames. Every frame joins the window, rejected or not.
    {
        const QString key = m_target + "|" + QString::number(iso);
        if (key != m_recentSkyKey) { m_recentSky.clear(); m_recentSkyKey = key; }
        if (m_recentSky.size() >= 5 && bgRate > 0 && (verdict == "clear" || verdict == "hazy")) {
            QList<double> v = m_recentSky; std::sort(v.begin(), v.end()); const double med = v[v.size() / 2];
            QList<double> dev; for (double x : v) dev << std::abs(x - med); std::sort(dev.begin(), dev.end());
            const double sigma = 1.4826 * dev[dev.size() / 2];
            // 8% and 3 sigma of the recent frames' own scatter: a bright sky (M92 2026-11-23, sky ~480) varies by under 5% and the burst was 17-21%, but a dark one (~36) by
            // +-20% from frame to frame, and the 8% alone threw out 27-34% of good dark frames (M1 11-12 Nov replayed: 158 of 588; with 3 sigma 15, and the burst still caught)
            if (med > 0 && bgRate > std::max(1.08 * med, med + 3 * sigma)) {
                verdict = "light_on"; o["cause"] = "light";
                reasons << QString("sky %1% above the last %2 frames (%3 against %4 ADU/s): a light switched on?").arg(int(std::lround((bgRate / med - 1) * 100))).arg(m_recentSky.size())
                               .arg(bgRate, 0, 'f', 0).arg(med, 0, 'f', 0);
            }
        }
        if (bgRate > 0) { m_recentSky.append(bgRate); while (m_recentSky.size() > 15) m_recentSky.removeFirst(); }
    }

    // Moon glow is decided here, before the stacking below, and for hazy frames too. Until 2026-11-24 it was set after the frame had been stacked, and only on clear frames, so
    // every moonlit frame went in: 844 of the 1897 in the M1 stack, with the sky up to 30x the dark rate.
    // The target's own moonless sky, once 5 dark frames with real stars (60 or more, the cloud test's bar) have been seen on it, on target; otherwise the one baseline.
    const QString tdKey = safeName(m_target) + "|" + isoKey;
    if (dark && bgRate > 0 && exposureS >= 8.0 && focus.stars >= 60 && m_target != "auto" && source != "unknown" && (!m_targetKnown || offTarget < 0.5)
        && verdict != "light_on" && verdict != "trailed") {
        QList<double>& v = m_targetDark[tdKey]; v.append(bgRate); while (v.size() > kTargetDarkKeep) v.removeFirst(); ++m_mapDirty;
    }
    double glowExcess = excess; QString glowBasis = "single_baseline";
    if (const QList<double> v = m_targetDark.value(tdKey); v.size() >= kTargetDarkMin) {
        glowBasis = "target_dark";
        QList<double> s = v; std::sort(s.begin(), s.end()); const double own = s[s.size() / 4];   // lower quartile: a hazy or lit-up dark frame must not raise it
        glowExcess = bgRate / own - 1.0; o["target_dark_rate"] = own; o["sky_excess_over_target_dark"] = glowExcess;
    }
    else if (m_glowRef.key == tdKey && m_glowRef.own > 0 && m_glowRef.at.isValid() && m_glowRef.at.secsTo(utc) < kGlowRefMaxAgeS) {
        glowBasis = "offsets"; glowExcess = bgRate / m_glowRef.own - 1.0; o["glow_reference_rate"] = m_glowRef.own; o["sky_excess_over_glow_reference"] = glowExcess;
    }
    else if (const double typ = typicalDarkRate(isoKey); typ > m_darkRate.value(isoKey)) {
        glowBasis = "typical_dark"; glowExcess = bgRate / typ - 1.0; o["typical_dark_rate"] = typ; o["sky_excess_over_typical_dark"] = glowExcess;
    }
    o["glow_basis"] = glowBasis;
    const bool ownBaseline = glowBasis != "single_baseline";
    const bool moonGlow = moonAlt > 0 && moonIll > 0.05 && (glowExcess > (ownBaseline ? kTargetGlow : 0.3) || gradient > 8);
    if ((verdict == "clear" || verdict == "hazy") && moonGlow) verdict = "moon_glow";

    // Stack the frame only if it is a usable one: clouds, patchy obstruction and wrong pointing would dilute the stack
    const bool stackable = haveStack && pointingOk && !filterUncertain && (verdict == "clear" || verdict == "hazy");
    if (stackable && m_autoStack) {
        const LiveStacker::Report added = m_stack.add(F, exposureS, m_minTransparency, iso, filter, captured);
        rep.accepted = added.accepted; rep.frames = added.frames;
        QJsonObject reg = o["registration"].toObject(); reg["stacked"] = added.accepted; reg["frames_in_stack"] = added.frames;
        if (added.trails) { reg["trails_masked"] = added.trails; reg["trail_pixels"] = added.trailPixels; }
        if (!added.reason.isEmpty()) reg["refused_because"] = added.reason;
        o["registration"] = reg;
    } else if (haveStack) {
        QJsonObject reg = o["registration"].toObject(); reg["stacked"] = false; reg["frames_in_stack"] = m_stack.frames();
        if (verdict != "clear" && verdict != "hazy") reg["refused_because"] = "frame judged " + verdict;
        else if (filterUncertain) reg["refused_because"] = QString("filter %1 (%2), the stack is %3: %4 of %5 good frames in a row needed to start a new stack")
                                                             .arg(filter, detectedFilter.isEmpty() ? QString("from FILTER") : QString("from the stars")).arg(m_stack.referenceFilter()).arg(m_filterSwitchRun).arg(kFilterSwitchFrames);
        o["registration"] = reg;
    }

    // --- sky brightness context (never overrides cloud, but explains it and flags what the moon or dawn are doing)
    QStringList notes;
    if (!refNote.isEmpty()) notes << refNote;
    if (!filterNote.isEmpty()) notes << filterNote;
    if (sunAlt > -12) notes << (sunAlt > -6 ? "bright twilight" : "twilight");
    if (moonGlow) notes << QString("moon glow (moon alt %1, illumination %2, separation %3 deg)").arg(moonAlt, 0, 'f', 0).arg(moonIll, 0, 'f', 2).arg(moonSep, 0, 'f', 0);
    else if (excess > 0.5 && dark) notes << "sky brighter than the dark baseline without the moon or sun up (light pollution, thin cloud lit from below, or dew)";
    if (verdict == "clear" && sunAlt > -12) verdict = "twilight";
    if (aa.alt < 20) notes << QString("low altitude (%1 deg): extinction, murk and obstructions likely").arg(aa.alt, 0, 'f', 0);
    o["notes"] = QJsonArray::fromStringList(notes);
    if (focus.valid && haveStack) { /* focus drift is left to the caller: compare hfr_px with earlier frames */ }

    // --- obstruction memory: only frames whose geometry is trustworthy count
    const bool good = verdict == "clear" || verdict == "moon_glow" || verdict == "twilight" || verdict == "hazy";
    QString cause = "none";
    if (!good && pointingOk && verdict != "unknown") {
        QStringList why;
        cause = classifyBad(aa.az, aa.alt, excess, dark, m_darkRate.contains(isoKey), &why);
        o["cause"] = cause; o["cause_reasons"] = QJsonArray::fromStringList(why);
    }
    if (good && verdict == "clear" && dark && m_darkRate.contains(isoKey) && pointingOk) noteGlare(aa.az, aa.alt, excess, utc);
    if (pointingOk && verdict != "unknown")
        noteSkyMap(aa.az, aa.alt, good ? Kind::Good : cause == "obstruction" ? Kind::Obstruction : cause == "cloud" ? Kind::Cloud : Kind::Unknown, utc);
    o["sky_map_bin"] = mapKey(aa.az, aa.alt);
    const QJsonObject bin = m_skyMap[mapKey(aa.az, aa.alt)].toObject();
    o["sky_map_history"] = QJsonObject{{"good", bin["good"].toInt()}, {"bad", bin["bad"].toInt()}, {"cloud", bin["cloud"].toInt()}, {"bad_nights", bin["bad_dates"].toArray().size()}, {"good_nights", bin["good_dates"].toArray().size()}};

    o["verdict"] = verdict; o["reasons"] = QJsonArray::fromStringList(reasons);
    o["stack"] = stackSummary();
    if (stackable && m_autoStack && rep.accepted && ++m_sinceSave >= 10) { saveStack(); m_sinceSave = 0; }
    if (m_mapDirty >= 20) { saveSkyMap(); m_mapDirty = 0; }
    return o;
}
