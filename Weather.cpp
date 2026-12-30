#include "Weather.hpp"

#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimeZone>
#include <QHash>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <vector>
extern "C" {
#include <jpeglib.h>
}
#include <QDir>
#include "AllSkyStars.hpp"
#include "Astro.hpp"

namespace Weather {

double quality(const Hour& h)
{
    double q = (1 - h.low / 100) * (1 - h.mid / 100) * (1 - 0.5 * h.high / 100);
    if (h.precipProb >= 40 || h.precip >= 0.1) q *= 0.2;
    if (h.visibilityM < 3000) q *= 0.3;
    if (h.temp - h.dew < 1.0) q *= 0.7;
    if (h.wind > 10) q *= 0.7;
    return std::max(0.0, std::min(1.0, q));
}

QJsonObject toJson(const Hour& h)
{
    auto r1 = [](double v) { return std::round(v * 10) / 10; };
    QJsonObject mj; for (auto it = h.models.constBegin(); it != h.models.constEnd(); ++it) mj[it.key()] = it.value();
    return {{"utc", h.utc.toString(Qt::ISODate)}, {"cloud", h.cloud}, {"low", h.low}, {"mid", h.mid}, {"high", h.high}, {"precip_prob", h.precipProb}, {"precip_mm", h.precip},
            {"visibility_km", r1(h.visibilityM / 1000)}, {"humidity", h.humidity}, {"dew_c", h.dew}, {"temp_c", h.temp}, {"wind_ms", h.wind}, {"gust_ms", h.gust}, {"quality", std::round(h.quality * 100) / 100}, {"q_min", std::round(h.qMin * 100) / 100}, {"q_max", std::round(h.qMax * 100) / 100}, {"q_model", std::round((h.qModel >= 0 ? h.qModel : h.quality) * 100) / 100}, {"obs_weight", std::round(h.obsWeight * 100) / 100}, {"models", mj}};
}

static const int kFetchDays = 16;   // always fetched and cached in full (the longest Open-Meteo model, GFS, reaches 16 days); callers get the days they ask for
static const QStringList kModels = {"ukmo_seamless", "ecmwf_ifs025", "ecmwf_aifs025_single", "icon_seamless", "gfs_seamless", "meteofrance_seamless", "knmi_seamless"};

static bool parse(const QJsonObject& d, const QJsonObject& multi, QVector<Hour>* out)
{
    const QJsonObject h = d["hourly"].toObject();
    const QJsonArray t = h["time"].toArray();
    if (t.isEmpty()) return false;
    auto col = [&](const char* k, int i, double def) { const QJsonArray a = h[k].toArray(); return i < a.size() && !a[i].isNull() ? a[i].toDouble() : def; };
    out->clear();
    for (int i = 0; i < t.size(); ++i) {
        Hour x;
        x.utc = QDateTime::fromString(t[i].toString(), "yyyy-MM-ddTHH:mm"); x.utc.setTimeZone(QTimeZone::UTC);
        x.cloud = col("cloud_cover", i, 0); x.low = col("cloud_cover_low", i, 0); x.mid = col("cloud_cover_mid", i, 0); x.high = col("cloud_cover_high", i, 0);
        x.precipProb = col("precipitation_probability", i, 0); x.precip = col("precipitation", i, 0); x.visibilityM = col("visibility", i, 1e5);
        x.humidity = col("relative_humidity_2m", i, 0); x.dew = col("dew_point_2m", i, 0); x.temp = col("temperature_2m", i, 10); x.wind = col("wind_speed_10m", i, 0); x.gust = col("wind_gusts_10m", i, x.wind);
        x.quality = quality(x);
        // several models: each one's cloud layers with the shared rain/visibility/dew/wind; blend = mean of the per-model qualities and layers
        const QJsonObject mh = multi["hourly"].toObject(); const QJsonArray mt = mh["time"].toArray();
        if (!mt.isEmpty() && i < mt.size() && mt[i] == t[i]) {
            double sq = 0, sl = 0, sm = 0, sh = 0, sc = 0; int n = 0; x.qMin = 1; x.qMax = 0;
            for (const QString& m : kModels) {
                const QJsonArray al = mh["cloud_cover_low_" + m].toArray(), am = mh["cloud_cover_mid_" + m].toArray(), ah = mh["cloud_cover_high_" + m].toArray(), ac = mh["cloud_cover_" + m].toArray();
                if (i >= al.size() || al[i].isNull() || i >= am.size() || am[i].isNull() || i >= ah.size() || ah[i].isNull()) continue;
                Hour y = x; y.low = al[i].toDouble(); y.mid = am[i].toDouble(); y.high = ah[i].toDouble();
                const double qm = quality(y); x.models[m] = std::round(qm * 100) / 100;
                sq += qm; sl += y.low; sm += y.mid; sh += y.high; sc += (i < ac.size() && !ac[i].isNull()) ? ac[i].toDouble() : y.low; ++n; x.qMin = std::min(x.qMin, qm); x.qMax = std::max(x.qMax, qm);
            }
            if (n >= 2) { x.quality = sq / n; x.low = sl / n; x.mid = sm / n; x.high = sh / n; x.cloud = sc / n; } else { x.models.clear(); x.qMin = x.qMax = x.quality; }
        } else x.qMin = x.qMax = x.quality;
        for (const QString& m : x.models.keys()) {
            const QJsonArray al = multi["hourly"].toObject()["cloud_cover_low_" + m].toArray(), am = multi["hourly"].toObject()["cloud_cover_mid_" + m].toArray(), ah = multi["hourly"].toObject()["cloud_cover_high_" + m].toArray();
            const QJsonArray ac = multi["hourly"].toObject()["cloud_cover_" + m].toArray();
            x.layers[m] = {al[i].toDouble(), am[i].toDouble(), ah[i].toDouble(), i < ac.size() && !ac[i].isNull() ? ac[i].toDouble() : al[i].toDouble()};
        }
        if (x.utc.isValid()) out->append(x);
    }
    return !out->isEmpty();
}

QJsonObject fetch(double lat, double lon, int days, int maxAgeMin, const QString& cacheDir, QVector<Hour>* out)
{
    const QString cachePath = QString("%1/weather_%2_%3.json").arg(cacheDir).arg(lat, 0, 'f', 2).arg(lon, 0, 'f', 2);
    QJsonObject cached; qint64 fetchedMs = 0;
    QFile cf(cachePath);
    if (cf.open(QIODevice::ReadOnly)) { cached = QJsonDocument::fromJson(cf.readAll()).object(); fetchedMs = qint64(cached["fetched_ms"].toDouble()); cf.close(); }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const bool cacheFull = cached["days"].toInt() >= kFetchDays;      // a cache written before the full fetch holds fewer days: refresh it
    const QDateTime until = QDateTime::currentDateTimeUtc().date().startOfDay(QTimeZone::UTC).addDays(std::max(1, std::min(days, kFetchDays)));   // Open-Meteo's forecast_days counts from today 00:00 UTC
    auto done = [&](const QJsonObject& data, const QJsonObject& multi, bool fromCache, qint64 when, const QString& note) {
        QVector<Hour> tmp; QVector<Hour>& v = out ? *out : tmp;
        if (!parse(data, multi, &v)) return QJsonObject{{"ok", false}, {"error", "forecast had no hourly data"}};
        v.erase(std::remove_if(v.begin(), v.end(), [&](const Hour& h) { return h.utc >= until; }), v.end());
        const QJsonObject nc = metarNowcast(lat, lon, cacheDir, 15, &v);
        QJsonArray hs; for (const Hour& h : v) hs.append(toJson(h));
        QJsonObject r{{"ok", true}, {"source", multi.isEmpty() ? "Open-Meteo (open-meteo.com)" : "Open-Meteo (open-meteo.com), blend of 7 models"}, {"cached", fromCache}, {"fetched", QDateTime::fromMSecsSinceEpoch(when, QTimeZone::UTC).toString(Qt::ISODate)}, {"hours", hs}};
        if (!note.isEmpty()) r["note"] = note;
        if (nc["ok"].toBool()) r["metar"] = nc;
        return r;
    };
    if (maxAgeMin > 0 && fetchedMs && cacheFull && now - fetchedMs < qint64(maxAgeMin) * 60000 && cached.contains("data")) return done(cached["data"].toObject(), cached["multi"].toObject(), true, fetchedMs, QString());

    QUrl url("https://api.open-meteo.com/v1/forecast");
    QUrlQuery q;
    q.addQueryItem("latitude", QString::number(lat, 'f', 4)); q.addQueryItem("longitude", QString::number(lon, 'f', 4));
    q.addQueryItem("hourly", "cloud_cover,cloud_cover_low,cloud_cover_mid,cloud_cover_high,precipitation_probability,precipitation,visibility,relative_humidity_2m,dew_point_2m,temperature_2m,wind_speed_10m,wind_gusts_10m");
    q.addQueryItem("forecast_days", QString::number(kFetchDays)); q.addQueryItem("past_days", "1");
    q.addQueryItem("timezone", "UTC"); q.addQueryItem("wind_speed_unit", "ms");
    url.setQuery(q);
    auto get = [](const QUrl& u, QString* err) {
        QNetworkAccessManager nam;
        QNetworkReply* rep = nam.get(QNetworkRequest(u));
        QEventLoop loop; QTimer::singleShot(15000, &loop, &QEventLoop::quit); QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        loop.exec();
        if (!rep->isFinished()) { *err = "timed out"; rep->abort(); }
        else if (rep->error() != QNetworkReply::NoError) *err = rep->errorString();
        const QByteArray body = err->isEmpty() ? rep->readAll() : QByteArray();
        rep->deleteLater();
        return body;
    };
    QString err;
    const QByteArray body = get(url, &err);
    if (err.isEmpty()) {
        const QJsonObject data = QJsonDocument::fromJson(body).object();
        if (data.contains("hourly")) {
            // second request: cloud layers from several models (the first, best-match request supplies rain, visibility, dew and wind)
            QUrl murl("https://api.open-meteo.com/v1/forecast"); QUrlQuery mq;
            mq.addQueryItem("latitude", QString::number(lat, 'f', 4)); mq.addQueryItem("longitude", QString::number(lon, 'f', 4));
            mq.addQueryItem("hourly", "cloud_cover,cloud_cover_low,cloud_cover_mid,cloud_cover_high"); mq.addQueryItem("models", kModels.join(","));
            mq.addQueryItem("forecast_days", QString::number(kFetchDays)); mq.addQueryItem("past_days", "1"); mq.addQueryItem("timezone", "UTC");
            murl.setQuery(mq);
            QString merr; const QJsonObject multi = QJsonDocument::fromJson(get(murl, &merr)).object();
            const QJsonObject usable = (merr.isEmpty() && multi.contains("hourly")) ? multi : QJsonObject();
            QFile f(cachePath);
            if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(QJsonObject{{"fetched_ms", double(now)}, {"days", kFetchDays}, {"data", data}, {"multi", usable}}).toJson(QJsonDocument::Compact));
            return done(data, usable, false, now, usable.isEmpty() ? "multi-model request failed (" + merr + "); single best-match model" : QString());
        }
        err = "unexpected reply: " + data["reason"].toString();
    }
    if (cached.contains("data")) return done(cached["data"].toObject(), cached["multi"].toObject(), true, fetchedMs, "forecast request failed (" + err + "); using the cached copy");
    return {{"ok", false}, {"error", "weather forecast unavailable: " + err}};
}

static QByteArray httpGet(const QUrl& u, QString* err)
{
    QNetworkAccessManager nam;
    QNetworkReply* rep = nam.get(QNetworkRequest(u));
    QEventLoop loop; QTimer::singleShot(10000, &loop, &QEventLoop::quit); QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    if (!rep->isFinished()) { *err = "timed out"; rep->abort(); }
    else if (rep->error() != QNetworkReply::NoError) *err = rep->errorString();
    const QByteArray body = err->isEmpty() ? rep->readAll() : QByteArray();
    rep->deleteLater();
    return body;
}

// --- Institute of Astronomy all-sky camera (tel05.ast.cam.ac.uk, a 576x720 greyscale fisheye frame every ~10 s) ----------------------------------------

namespace {
struct JpegErr { jpeg_error_mgr pub; jmp_buf jb; };
bool decodeGray(const QByteArray& data, int* w, int* h, std::vector<unsigned char>* px)
{
    jpeg_decompress_struct c; JpegErr err; c.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = [](j_common_ptr cp) { longjmp(reinterpret_cast<JpegErr*>(cp->err)->jb, 1); };
    if (setjmp(err.jb)) { jpeg_destroy_decompress(&c); return false; }
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, reinterpret_cast<const unsigned char*>(data.constData()), data.size());
    jpeg_read_header(&c, TRUE); c.out_color_space = JCS_GRAYSCALE;
    jpeg_start_decompress(&c);
    *w = int(c.output_width); *h = int(c.output_height); px->assign(size_t(*w) * *h, 0);
    while (c.output_scanline < c.output_height) { JSAMPROW row = px->data() + size_t(c.output_scanline) * *w; jpeg_read_scanlines(&c, &row, 1); }
    jpeg_finish_decompress(&c); jpeg_destroy_decompress(&c);
    return true;
}
}

// Low-precision solar altitude (degrees), enough to tell day from twilight from night for the all-sky camera's trust.
static double sunAltitudeDeg(double latDeg, double lonDeg, const QDateTime& utc)
{
    const double kPi = 3.14159265358979323846, n = utc.toMSecsSinceEpoch() / 86400000.0 + 2440587.5 - 2451545.0;
    auto wrap = [](double d) { d = std::fmod(d, 360.0); return d < 0 ? d + 360.0 : d; };
    const double L = wrap(280.460 + 0.9856474 * n), g = wrap(357.528 + 0.9856003 * n) * kPi / 180.0, lam = (L + 1.915 * std::sin(g) + 0.020 * std::sin(2 * g)) * kPi / 180.0, eps = (23.439 - 0.0000004 * n) * kPi / 180.0;
    const double ra = std::atan2(std::cos(eps) * std::sin(lam), std::cos(lam)), dec = std::asin(std::sin(eps) * std::sin(lam));
    const double gmst = wrap(280.46061837 + 360.98564736629 * n), ha = (gmst + lonDeg) * kPi / 180.0 - ra, lat = latDeg * kPi / 180.0;
    return std::asin(std::sin(dec) * std::sin(lat) + std::cos(dec) * std::cos(lat) * std::cos(ha)) * 180.0 / kPi;
}

// --- night: catalogue stars ---
// Fisheye model of the IoA camera from 447 matches of V < 2.6 stars over 25 frames, 2026-10-21 19:30-22:00 UTC (median error 0.74 px): the optical axis is tilted 9.3 deg
// off the zenith, the pixels are 6% wider than tall (a PAL frame on its side), r = f theta (1 + k (theta/90)^2 + k2 (theta/90)^4) with theta from the axis.
namespace {
struct Fisheye { double cx = 291.474, cy = 361.049, f = 5.27319, rotDeg = 6.4156, k = -0.27890, k2 = 0.28957, tiltDeg = 9.27124, tiltAzDeg = -95.0409, asp = 1.06004; };
const Astro::Site kIoA{52.2127, 0.0942};

void fisheyeProject(const Fisheye& g, double dRotDeg, double altDeg, double azDeg, double* x, double* y)
{
    const double d2r = M_PI / 180, a = altDeg * d2r, z = azDeg * d2r, t = g.tiltDeg * d2r, p = g.tiltAzDeg * d2r;
    const double v[3] = {std::cos(a) * std::sin(z), std::cos(a) * std::cos(z), std::sin(a)};            // east, north, up
    const double ax[3] = {std::sin(t) * std::sin(p), std::sin(t) * std::cos(p), std::cos(t)};
    double n[3] = {-ax[0] * ax[1], 1 - ax[1] * ax[1], -ax[2] * ax[1]}; const double nn = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);   // north, square to the axis
    for (double& c : n) c /= nn;
    const double e[3] = {n[1] * ax[2] - n[2] * ax[1], n[2] * ax[0] - n[0] * ax[2], n[0] * ax[1] - n[1] * ax[0]};
    const double th = std::acos(std::clamp(v[0] * ax[0] + v[1] * ax[1] + v[2] * ax[2], -1.0, 1.0)) / d2r;
    const double ph = std::atan2(v[0] * e[0] + v[1] * e[1] + v[2] * e[2], v[0] * n[0] + v[1] * n[1] + v[2] * n[2]) / d2r;
    const double u = th / 90, r = g.f * th * (1 + g.k * u * u + g.k2 * u * u * u * u), ang = (ph + g.rotDeg + dRotDeg) * d2r;
    *x = g.cx - g.asp * r * std::sin(ang); *y = g.cy - r * std::cos(ang);
}

double medianOf(std::vector<int>& v)
{
    const size_t m = v.size() / 2; std::nth_element(v.begin(), v.begin() + m, v.end()); const int hi = v[m];
    if (v.size() % 2) return hi;
    return 0.5 * (hi + *std::max_element(v.begin(), v.begin() + m));
}
}

QJsonObject allSkyStars(const QByteArray& jpeg, const QDateTime& utc, const QString& stateDir, bool saveOffset)
{
    int w = 0, h = 0; std::vector<unsigned char> px;
    if (!decodeGray(jpeg, &w, &h, &px) || w < 100 || h < 100) return {{"ok", false}, {"error", "all-sky image unreadable"}};
    auto at = [&](int x, int y) { return int(px[size_t(y) * w + x]); };
    // point sources: over a 9x9 median background by 4 noise sigma, the highest in their 5x5; the clock overlay (top 30 rows) is skipped
    std::vector<int> d(size_t(w) * h, 0), win; win.reserve(81);
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        win.clear();
        for (int j = -4; j <= 4; ++j) for (int i = -4; i <= 4; ++i) win.push_back(at(std::clamp(x + i, 0, w - 1), std::clamp(y + j, 0, h - 1)));
        d[size_t(y) * w + x] = at(x, y) - int(medianOf(win));
    }
    std::vector<int> tmp = d; const double dmed = medianOf(tmp); for (int& c : tmp) c = int(std::abs(c - dmed) * 2); const double sd = std::max(1.4826 * medianOf(tmp) / 2, 1.0);
    std::vector<unsigned char> det(size_t(w) * h, 0);
    for (int y = 32; y < h - 2; ++y) for (int x = 2; x < w - 2; ++x) {
        const int c = d[size_t(y) * w + x]; if (c <= 4 * sd) continue;
        bool peak = true; for (int j = -2; j <= 2 && peak; ++j) for (int i = -2; i <= 2; ++i) if (d[size_t(y + j) * w + x + i] > c) { peak = false; break; }
        det[size_t(y) * w + x] = peak;
    }
    auto detNear = [&](double x, double y) {          // a point source within 2 px
        const int xi = int(std::lround(x)), yi = int(std::lround(y));
        for (int j = -2; j <= 2; ++j) for (int i = -2; i <= 2; ++i) { const int xx = xi + i, yy = yi + j;
            if (xx >= 0 && yy >= 0 && xx < w && yy < h && det[size_t(yy) * w + xx] && std::hypot(xx - x, yy - y) <= 2.0) return true; }
        return false;
    };
    // stars up: alt/az through Astro (J2000 precessed to the date)
    struct Up { double alt, az, v; }; std::vector<Up> up;
    for (int i = 0; i < AllSkyStars::kCount; ++i) {
        const auto& s = AllSkyStars::kStars[i]; const Astro::AltAz aa = Astro::altAz({s.raHours, s.decDeg}, kIoA, utc);
        if (aa.alt > 25) up.push_back({aa.alt, aa.az, s.v});
    }
    const Fisheye g;
    // re-centre: shift (+-9 px) and turn (+-2 deg) that put the most V <= 3 stars on a point source
    int best = 0, nBright = 0; double bx = 0, by = 0, br = 0;
    for (double dr = -2; dr <= 2.001; dr += 0.5) {
        std::vector<std::pair<double, double>> p0;
        for (const Up& u : up) if (u.v <= 3.0) { double x, y; fisheyeProject(g, dr, u.alt, u.az, &x, &y); p0.push_back({x, y}); }
        nBright = int(p0.size());
        for (int dx = -9; dx <= 9; ++dx) for (int dy = -9; dy <= 9; ++dy) {
            int n = 0; for (const auto& q : p0) n += detNear(q.first + dx, q.second + dy);
            if (n > best) { best = n; bx = dx; by = dy; br = dr; }
        }
    }
    const QString offPath = stateDir + "/allsky_offset.json";
    QJsonObject off; { QFile f(offPath); if (f.open(QIODevice::ReadOnly)) off = QJsonDocument::fromJson(f.readAll()).object(); }
    const bool fitted = best >= 12;                     // fewer is what chance alignments reach on cloud: keep the last good fit
    if (fitted) {
        off = QJsonObject{{"dx", bx}, {"dy", by}, {"drot", br}, {"matches", best}, {"of", nBright}, {"time", utc.toString(Qt::ISODate)}};
        if (saveOffset) { QFile f(offPath); if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(off).toJson(QJsonDocument::Compact)); }
    }
    const double ox = off["dx"].toDouble(), oy = off["dy"].toDouble(), orot = off["drot"].toDouble();
    // each V <= 3.5 star: its brightest pixel within 1 px of the prediction over the median of a 5..9 px annulus, in the annulus' noise; seen above 4
    int tested = 0, seen = 0; QJsonArray each;                       // each: [alt, az, seen] per tested star, for where on the sky it is clear
    for (const Up& u : up) {
        double x, y; fisheyeProject(g, orot, u.alt, u.az, &x, &y); const int xi = int(std::lround(x + ox)), yi = int(std::lround(y + oy));
        if (xi < 10 || yi < 40 || xi >= w - 10 || yi >= h - 10) continue;
        std::vector<int> ann; int pk = -1;
        for (int j = -9; j <= 9; ++j) for (int i = -9; i <= 9; ++i) { const double r = std::hypot(i, j); const int c = at(xi + i, yi + j);
            if (r >= 5 && r <= 9) ann.push_back(c);
            if (std::abs(i) <= 1 && std::abs(j) <= 1) pk = std::max(pk, c); }
        const double b = medianOf(ann); for (int& c : ann) c = int(std::lround(std::abs(c - b) * 2)); const double s = std::max(1.4826 * medianOf(ann) / 2, 1.0);
        const bool vis = (pk - b) / s > 4;
        ++tested; if (vis) ++seen; each.append(QJsonArray{std::round(u.alt * 10) / 10, std::round(u.az * 10) / 10, vis ? 1 : 0});
    }
    if (tested < 20) return {{"ok", false}, {"error", "too few catalogue stars in the frame"}, {"tested", tested}};
    // Clear frames show 65-85% of them (the Moon 79% up; the dome, the wall and the trees hide some for good), overcast 0-3% (11 nights, 2026-10-11..22): 75% counts as clear.
    const double frac = double(seen) / tested, cover = std::clamp(1.0 - frac / 0.75, 0.0, 1.0);
    return {{"ok", true}, {"method", "stars"}, {"cover", cover}, {"tested", tested}, {"visible", seen}, {"visible_frac", frac}, {"bright_matches", best}, {"bright_up", nBright},
            {"offset_fitted", fitted}, {"offset", off}, {"noise", sd}, {"stars", each}};
}

/// Cloud fraction (0..1) from the latest frame. With the Sun below -15 deg: allSkyStars (catalogue stars seen). Otherwise, over the central 75% of the fisheye radius
/// (zenith angle up to about 65 deg, which clears the dome, wall and trees at the edge), the daytime/twilight method calibrated on one frame: pixels more than 25 grey levels
/// above the 20th percentile (clear sky, capped at 90) count as cloud.
/// Returns ok=false when the frame is stale or the method cannot judge it.
static QJsonObject allSkyCover(const QString& dir, double* cover, QDateTime* when, double sunAlt)
{
    const QString img = dir + "/allsky_latest.jpg", meta = dir + "/allsky_latest.json";
    QJsonObject m; { QFile f(meta); if (f.open(QIODevice::ReadOnly)) m = QJsonDocument::fromJson(f.readAll()).object(); }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!QFile::exists(img) || nowMs - qint64(m["fetched_ms"].toDouble()) > 5 * 60000) {
        QNetworkAccessManager nam; QNetworkRequest rq{QUrl("http://tel05.ast.cam.ac.uk/images/latest_image.jpg")};
        QNetworkReply* rep = nam.get(rq);
        QEventLoop loop; QTimer::singleShot(10000, &loop, &QEventLoop::quit); QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit); loop.exec();
        if (rep->isFinished() && rep->error() == QNetworkReply::NoError) {
            const QByteArray body = rep->readAll(); const QDateTime lm = rep->header(QNetworkRequest::LastModifiedHeader).toDateTime().toUTC();
            if (body.size() > 1000) {
                QFile f(img); if (f.open(QIODevice::WriteOnly)) { f.write(body); f.close(); }
                m = QJsonObject{{"fetched_ms", double(nowMs)}, {"modified", lm.isValid() ? lm.toString(Qt::ISODate) : QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}};
                QFile mf(meta); if (mf.open(QIODevice::WriteOnly)) mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
                // archive a frame every 10 minutes (about 80 KB each, kept for 400 days) so tools/sky_history.py can line them up with the telescope's frames, the forecast and the labels
                QDir ad(dir + "/allsky"); ad.mkpath(".");
                const QString stamp = QDateTime::currentDateTimeUtc().toString("yyyyMMdd_HHmm");
                const QStringList have = ad.entryList({"*.jpg"}, QDir::Files, QDir::Name);
                if (have.isEmpty() || QDateTime::fromString(have.last().left(13), "yyyyMMdd_HHmm").secsTo(QDateTime::currentDateTimeUtc()) >= 600) QFile::copy(img, ad.filePath(stamp + ".jpg"));
                for (const QString& n : have) if (QDateTime::fromString(n.left(13), "yyyyMMdd_HHmm").secsTo(QDateTime::currentDateTimeUtc()) > 400 * 86400LL) ad.remove(n);
            }
        } else rep->abort();
        rep->deleteLater();
    }
    QFile f(img); if (!f.open(QIODevice::ReadOnly)) return {{"ok", false}, {"error", "all-sky image unavailable"}};
    const QDateTime mod = QDateTime::fromString(m["modified"].toString(), Qt::ISODate);
    if (!mod.isValid() || mod.secsTo(QDateTime::currentDateTimeUtc()) > 1200) return {{"ok", false}, {"error", "all-sky image is stale"}};
    const QByteArray jpeg = f.readAll();
    // between the Sun at -8 and -15 deg neither method works: too few stars for the star count, and the brightness method (fitted to frames down to -5 deg) reads the darkening
    // sky as cloud (88% at -10.5 deg on 30 Oct 2026 while every airport within 60 km reported clear; it emptied the planner and would have stopped autorun's initialize)
    if (sunAlt < -8 && sunAlt >= -15) return {{"ok", false}, {"error", QString("deep twilight (Sun %1 deg): the all-sky camera is not used between -8 and -15 deg").arg(sunAlt, 0, 'f', 1)}, {"sun_alt", sunAlt}};
    if (sunAlt < -15) {
        QJsonObject r = allSkyStars(jpeg, mod, dir, true);
        if (r["ok"].toBool()) { *cover = r["cover"].toDouble(); *when = mod; }
        r["sun_alt"] = sunAlt; r["image_time"] = mod.toString(Qt::ISODate); return r;
    }
    int w = 0, h = 0; std::vector<unsigned char> px;
    if (!decodeGray(jpeg, &w, &h, &px)) return {{"ok", false}, {"error", "all-sky image unreadable"}};
    std::vector<unsigned char> v; const double cx = w / 2.0, cy = h / 2.0, rmax = 0.75 * w / 2.0;
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) if (std::hypot(x - cx, y - cy) < rmax) v.push_back(px[size_t(y) * w + x]);
    if (v.size() < 1000) return {{"ok", false}, {"error", "all-sky image has an unexpected size"}};
    std::vector<unsigned char> sorted = v; std::sort(sorted.begin(), sorted.end());
    const double p20 = sorted[sorted.size() / 5], med = sorted[sorted.size() / 2];
    if (med < 45) return {{"ok", false}, {"error", "all-sky image too dark for the daytime method"}, {"median", med}};
    // The camera auto-exposes and cloud contrast falls as the light does, so the margin over clear sky shrinks in twilight: 25 grey levels by day, down to ~9 at the Sun -5 deg
    // (provisional, fitted to two labelled frames: 16:23 BST about 30% cloud and 18:44 BST overcast, 2026-10-11).
    const double margin = 25.0 * std::clamp((sunAlt + 8.0) / 8.0, 0.35, 1.0);
    const double thr = std::min(p20, 90.0) + margin; size_t n = 0; for (unsigned char c : v) if (c > thr) ++n;
    *cover = double(n) / v.size(); *when = mod;
    return {{"ok", true}, {"cover", *cover}, {"median", med}, {"p20", p20}, {"margin", margin}, {"sun_alt", sunAlt}, {"image_time", mod.toString(Qt::ISODate)}};
}

QJsonObject satelliteCloud(double lat, double lon, const QString& cacheDir)
{
    const QString path = cacheDir + "/satellite_cloud.json";
    { QFile cf(path); if (cf.open(QIODevice::ReadOnly)) { const QJsonObject c = QJsonDocument::fromJson(cf.readAll()).object();
        if (std::abs(c["lat"].toDouble() - lat) < 1e-3 && std::abs(c["lon"].toDouble() - lon) < 1e-3
            && QDateTime::currentMSecsSinceEpoch() - qint64(c["fetched_ms"].toDouble()) < 5 * 60000) return c; } }
    const double dlat = 0.3, dlon = 0.5; const int W = 100, H = 60;              // 67 x 68 km, ~0.7 km a pixel (the mask itself is ~3 x 6 km here)
    QDateTime t = QDateTime::currentDateTimeUtc().addSecs(-20 * 60);
    t = QDateTime(t.date(), QTime(t.time().hour(), t.time().minute() / 15 * 15), QTimeZone::UTC);
    QString lastErr;
    for (int k = 0; k < 4; ++k, t = t.addSecs(-900)) {
        QUrl url("https://view.eumetsat.int/geoserver/ows"); QUrlQuery q;
        for (const auto& kv : std::initializer_list<std::pair<const char*, QString>>{{"service", "WMS"}, {"version", "1.3.0"}, {"request", "GetMap"}, {"layers", "msg_fes:clm"}, {"styles", ""},
                 {"crs", "EPSG:4326"}, {"format", "image/jpeg"}, {"width", QString::number(W)}, {"height", QString::number(H)}, {"time", t.toString("yyyy-MM-ddTHH:mm:00Z")},
                 {"bbox", QString("%1,%2,%3,%4").arg(lat - dlat, 0, 'f', 4).arg(lon - dlon, 0, 'f', 4).arg(lat + dlat, 0, 'f', 4).arg(lon + dlon, 0, 'f', 4)}})
            q.addQueryItem(kv.first, kv.second);
        url.setQuery(q);
        QString err; const QByteArray img = httpGet(url, &err);
        if (!err.isEmpty()) { lastErr = err; continue; }
        if (!img.startsWith("\xFF\xD8")) { lastErr = "no image for " + t.toString("HH:mm"); continue; }   // a service exception: that image is not out yet
        int w = 0, h = 0; std::vector<unsigned char> px;
        if (!decodeGray(img, &w, &h, &px) || w != W || h != H) { lastErr = "satellite image unreadable"; continue; }
        const double kmLat = 111.2, kmLon = 111.2 * std::cos(lat * 3.14159265358979 / 180);
        double n[3] = {0, 0, 0}, c[3] = {0, 0, 0}; const double r[3] = {5, 15, 30};
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            const double la = lat + dlat - (y + 0.5) * 2 * dlat / H, lo = lon - dlon + (x + 0.5) * 2 * dlon / W;
            const double d = std::hypot((la - lat) * kmLat, (lo - lon) * kmLon);
            const bool cloud = px[size_t(y) * W + x] > 190;                        // between clear land (~113) and cloud (255), clear of JPEG ringing
            for (int i = 0; i < 3; ++i) if (d <= r[i]) { ++n[i]; c[i] += cloud; }
        }
        const QJsonObject out{{"ok", true}, {"lat", lat}, {"lon", lon}, {"fetched_ms", double(QDateTime::currentMSecsSinceEpoch())}, {"image_time", t.toString(Qt::ISODate)},
                              {"seen_time", t.addSecs(12 * 60).toString(Qt::ISODate)}, {"cover_5km", c[0] / n[0]}, {"cover_15km", c[1] / n[1]}, {"cover_30km", c[2] / n[2]},
                              {"source", "EUMETSAT Meteosat cloud mask (msg_fes:clm)"}};
        QFile f(path); if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(out).toJson(QJsonDocument::Compact));
        QFile hf(cacheDir + "/satellite_history.jsonl"); if (hf.open(QIODevice::Append)) hf.write(QJsonDocument(out).toJson(QJsonDocument::Compact) + "\n");
        return out;
    }
    // a failure is cached too, so an outage costs one round of attempts every 5 min rather than one per call
    const QJsonObject bad{{"ok", false}, {"lat", lat}, {"lon", lon}, {"fetched_ms", double(QDateTime::currentMSecsSinceEpoch())}, {"error", lastErr.isEmpty() ? QString("no satellite image") : lastErr}};
    QFile f(path); if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(bad).toJson(QJsonDocument::Compact));
    return bad;
}

QJsonObject northSeaStratocumulus(double lat, double lon, const QString& cacheDir)
{
    metarNowcast(lat, lon, cacheDir, 10, nullptr);                              // refreshes the cached reports
    QFile cf(QString("%1/metar_%2_%3.json").arg(cacheDir).arg(lat, 0, 'f', 2).arg(lon, 0, 'f', 2));
    if (!cf.open(QIODevice::ReadOnly)) return {{"ok", false}, {"error", "no METAR reports"}};
    const QJsonArray reports = QJsonDocument::fromJson(cf.readAll()).object()["reports"].toArray();
    QMap<QString, QJsonObject> latest;
    for (const QJsonValue& v : reports) {
        const QJsonObject r = v.toObject(); const QString id = r["icaoId"].toString();
        if (!latest.contains(id) || latest[id]["obsTime"].toDouble() < r["obsTime"].toDouble()) latest[id] = r;
    }
    const double kmLat = 111.2, kmLon = 111.2 * std::cos(lat * 3.14159265358979 / 180);
    std::vector<double> pres, spd, bases; double wx = 0, wy = 0; int n = 0, sc = 0; QStringList ids;
    for (const QJsonObject& r : latest) {
        const double d = std::hypot((r["lat"].toDouble() - lat) * kmLat, (r["lon"].toDouble() - lon) * kmLon);
        if (d > 60 || QDateTime::fromSecsSinceEpoch(qint64(r["obsTime"].toDouble()), QTimeZone::UTC).secsTo(QDateTime::currentDateTimeUtc()) > 5400) continue;
        ++n; ids << r["icaoId"].toString();
        if (r["altim"].isDouble()) pres.push_back(r["altim"].toDouble());
        if (r["wdir"].isDouble() && r["wspd"].isDouble()) {                     // "VRB" is a string: light and variable, no direction
            const double a = r["wdir"].toDouble() * 3.14159265358979 / 180; wx += std::cos(a); wy += std::sin(a);
        }
        if (r["wspd"].isDouble()) spd.push_back(r["wspd"].toDouble());
        double low = -1;
        for (const QJsonValue& l : r["clouds"].toArray()) {
            const QString c = l.toObject()["cover"].toString(); const double b = l.toObject()["base"].toDouble(-1);
            if ((c == "SCT" || c == "BKN" || c == "OVC") && b >= 2000 && b <= 6000 && (low < 0 || b < low)) low = b;
        }
        if (low >= 0) { ++sc; bases.push_back(low); }
    }
    if (n < 4) return {{"ok", false}, {"error", QString("only %1 airports within 60 km reported in the last 90 min").arg(n)}};
    auto median = [](std::vector<double> v) { if (v.empty()) return std::nan(""); std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
    const double p = median(pres), kt = median(spd), base = median(bases);
    const bool hasDir = wx != 0 || wy != 0;
    const double from = hasDir ? std::fmod(std::atan2(wy, wx) * 180 / 3.14159265358979 + 360, 360) : std::nan("");
    const bool high = p >= 1025, seaWind = hasDir && (from >= 330 || from <= 120) && kt <= 12, deck = 2 * sc >= n;
    QStringList why;
    why << QString("pressure %1 hPa%2").arg(p, 0, 'f', 0).arg(high ? "" : " (under 1025)")
        << (hasDir ? QString("wind from %1 deg at %2 kt%3").arg(from, 0, 'f', 0).arg(kt, 0, 'f', 0).arg(seaWind ? "" : " (not a light wind off the North Sea)") : QString("wind variable"))
        << QString("%1 of %2 airports report cloud at 2000-6000 ft%3").arg(sc).arg(n).arg(deck ? QString(" (median base %1 ft)").arg(base, 0, 'f', 0) : QString(" (fewer than half)"));
    return {{"ok", true}, {"pattern", high && seaWind && deck}, {"stations", QJsonArray::fromStringList(ids)}, {"pressure_hpa", p}, {"wind_from_deg", hasDir ? QJsonValue(std::round(from)) : QJsonValue()},
            {"wind_kt", kt}, {"sc_stations", sc}, {"base_ft", bases.empty() ? QJsonValue() : QJsonValue(base)}, {"why", why.join("; ")}};
}

QJsonObject metarWind(double lat, double lon, const QString& cacheDir)
{
    metarNowcast(lat, lon, cacheDir, 10, nullptr);                              // refreshes the cached reports
    QFile cf(QString("%1/metar_%2_%3.json").arg(cacheDir).arg(lat, 0, 'f', 2).arg(lon, 0, 'f', 2));
    if (!cf.open(QIODevice::ReadOnly)) return {{"ok", false}, {"error", "no METAR reports"}};
    const QJsonArray reports = QJsonDocument::fromJson(cf.readAll()).object()["reports"].toArray();
    QMap<QString, QJsonObject> latest;
    for (const QJsonValue& v : reports) {
        const QJsonObject r = v.toObject(); const QString id = r["icaoId"].toString();
        if (!latest.contains(id) || latest[id]["obsTime"].toDouble() < r["obsTime"].toDouble()) latest[id] = r;
    }
    const double kmLat = 111.2, kmLon = 111.2 * std::cos(lat * 3.14159265358979 / 180);
    std::vector<double> spd; double gust = -1; QString gustAt; QStringList ids;
    for (const QJsonObject& r : latest) {
        const double d = std::hypot((r["lat"].toDouble() - lat) * kmLat, (r["lon"].toDouble() - lon) * kmLon);
        if (d > 60 || QDateTime::fromSecsSinceEpoch(qint64(r["obsTime"].toDouble()), QTimeZone::UTC).secsTo(QDateTime::currentDateTimeUtc()) > 5400) continue;
        if (!r["wspd"].isDouble()) continue;
        ids << r["icaoId"].toString(); spd.push_back(r["wspd"].toDouble());
        if (r["wgst"].isDouble() && r["wgst"].toDouble() > gust) { gust = r["wgst"].toDouble(); gustAt = r["icaoId"].toString(); }
    }
    if (spd.size() < 3) return {{"ok", false}, {"error", QString("only %1 airports within 60 km reported wind in the last 90 min").arg(spd.size())}};
    std::sort(spd.begin(), spd.end());
    const double kt = spd[spd.size() / 2], ktToMs = 0.5144;
    const double est = std::max(gust * ktToMs, kt * ktToMs * kGustFactor);
    QString why = QString("median wind %1 kt (%2 m/s) at %3 airports").arg(kt, 0, 'f', 0).arg(kt * ktToMs, 0, 'f', 1).arg(ids.size());
    if (gust > 0) why += QString(", gusting %1 kt at %2").arg(gust, 0, 'f', 0).arg(gustAt);
    why += QString("; estimated gust %1 m/s").arg(est, 0, 'f', 1);
    return {{"ok", true}, {"stations", QJsonArray::fromStringList(ids)}, {"wind_kt", kt}, {"gust_kt", gust > 0 ? QJsonValue(gust) : QJsonValue()}, {"gust_ms", std::round(est * 10) / 10},
            {"over_limit", est > kGustLimitMs}, {"why", why}};
}

QJsonObject metarNowcast(double lat, double lon, const QString& cacheDir, int maxAgeMin, QVector<Hour>* hours)
{
    // reports from the last 3 hours of stations in a box around the site (aviationweather.gov, free, no key); cached so repeated calls are cheap
    const QString path = QString("%1/metar_%2_%3.json").arg(cacheDir).arg(lat, 0, 'f', 2).arg(lon, 0, 'f', 2);
    QJsonArray reports; qint64 fetchedMs = 0;
    QFile cf(path);
    if (cf.open(QIODevice::ReadOnly)) { const QJsonObject c = QJsonDocument::fromJson(cf.readAll()).object(); reports = c["reports"].toArray(); fetchedMs = qint64(c["fetched_ms"].toDouble()); cf.close(); }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!fetchedMs || nowMs - fetchedMs > qint64(maxAgeMin) * 60000) {
        QUrl url("https://aviationweather.gov/api/data/metar"); QUrlQuery q;
        q.addQueryItem("bbox", QString("%1,%2,%3,%4").arg(lat - 0.7, 0, 'f', 2).arg(lon - 1.1, 0, 'f', 2).arg(lat + 0.7, 0, 'f', 2).arg(lon + 1.1, 0, 'f', 2));
        q.addQueryItem("format", "json"); q.addQueryItem("hours", "3");
        url.setQuery(q);
        QString err; const QJsonArray fresh = QJsonDocument::fromJson(httpGet(url, &err)).array();
        if (err.isEmpty() && !fresh.isEmpty()) {
            reports = fresh; fetchedMs = nowMs;
            QFile f(path); if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(QJsonObject{{"fetched_ms", double(nowMs)}, {"reports", reports}}).toJson(QJsonDocument::Compact));
            QFile hf(cacheDir + "/metar_history.jsonl"); if (hf.open(QIODevice::Append)) hf.write(QJsonDocument(QJsonObject{{"fetched_ms", double(nowMs)}, {"reports", reports}}).toJson(QJsonDocument::Compact) + "\n");   // every fetch is kept: observed cover history to set against the forecast
        }
    }
    if (reports.isEmpty() || nowMs - fetchedMs > 3 * 3600 * 1000LL) return {{"ok", false}, {"error", "no METAR reports"}};

    // latest report per station within 60 km and 90 minutes; cover from the highest-covering layer below 20000 ft (automatic stations report to 12000 ft, so thin high cloud is invisible)
    auto oktas = [](const QString& c) { return c == "OVC" || c == "VV" ? 1.0 : c == "BKN" ? 0.75 : c == "SCT" ? 0.44 : c == "FEW" ? 0.19 : 0.0; };
    QMap<QString, QJsonObject> latest;
    for (const QJsonValue& v : reports) {
        const QJsonObject r = v.toObject(); const QString id = r["icaoId"].toString();
        if (!r.contains("obsTime") || (latest.contains(id) && latest[id]["obsTime"].toDouble() >= r["obsTime"].toDouble())) continue;
        latest[id] = r;
    }
    const double kmLat = 111.2, kmLon = 111.2 * std::cos(lat * 3.14159265358979 / 180);
    double sw = 0, sc = 0; QDateTime newest; QJsonArray st;
    for (const QJsonObject& r : latest) {
        const QDateTime t = QDateTime::fromSecsSinceEpoch(qint64(r["obsTime"].toDouble()), QTimeZone::UTC);
        const double d = std::hypot((r["lat"].toDouble() - lat) * kmLat, (r["lon"].toDouble() - lon) * kmLon);
        if (d > 60 || t.secsTo(QDateTime::currentDateTimeUtc()) > 5400) continue;
        double c = 0; for (const QJsonValue& l : r["clouds"].toArray()) if (l.toObject()["base"].isNull() || l.toObject()["base"].toDouble() < 20000) c = std::max(c, oktas(l.toObject()["cover"].toString()));
        const double w = 1.0 / ((d + 10) * (d + 10));
        sw += w; sc += w * c; if (!newest.isValid() || t > newest) newest = t;
        st.append(QJsonObject{{"id", r["icaoId"]}, {"km", std::round(d)}, {"cover", c}, {"raw", r["rawOb"]}});
    }
    // a sky report from the observer at the site (sky-report command) outweighs every airport
    QFile sf(cacheDir + "/sky_report.json");
    if (sf.open(QIODevice::ReadOnly)) {
        const QJsonObject r = QJsonDocument::fromJson(sf.readAll()).object(); sf.close();
        const QDateTime t = QDateTime::fromString(r["time"].toString(), Qt::ISODate);
        if (t.isValid() && t.secsTo(QDateTime::currentDateTimeUtc()) < 5400) {
            const double w = 1.0;                                    // the observer looking at the sky outweighs the camera (0.1) and every airport (under 0.01 each)
            sw += w; sc += w * r["cover_pct"].toDouble() / 100; if (!newest.isValid() || t > newest) newest = t;
            st.append(QJsonObject{{"id", "observer"}, {"km", 0}, {"cover", r["cover_pct"].toDouble() / 100}, {"raw", "sky-report"}});
        }
    }
    { double ac = 0; QDateTime at; const double sunAlt = sunAltitudeDeg(lat, lon, QDateTime::currentDateTimeUtc());
      const QJsonObject a = allSkyCover(cacheDir, &ac, &at, sunAlt);
      // the camera is trusted fully by day; in twilight its auto-exposed picture is a weaker guide, so its weight falls to 15% by the Sun -6 deg (the airports and models count for more);
      // at night the star count is trusted fully again (it saw the 2026-10-21 altocumulus clear at 19:45 UTC and the cloud arrive at 00:00, which Stansted only reported at 00:20)
      const bool stars = a["method"].toString() == "stars";
      const double wCam = stars ? 0.1 : 0.1 * std::clamp((sunAlt + 6.0) / 6.0, 0.15, 1.0);
      if (a["ok"].toBool()) { sw += wCam; sc += wCam * ac; if (!newest.isValid() || at > newest) newest = at; st.append(QJsonObject{{"id", "allsky"}, {"km", 0}, {"cover", ac}, {"raw", QString(stars ? "IoA all-sky camera (%1 of %2 stars), " : "IoA all-sky camera%1%2, ").arg(stars ? QString::number(a["visible"].toInt()) : "").arg(stars ? QString::number(a["tested"].toInt()) : "") + at.toString(Qt::ISODate)}}); }
      else st.append(QJsonObject{{"id", "allsky"}, {"error", a["error"]}}); }
    // the satellite sees the cloud over the site itself, every 15 min (3 Nov 2026: it caught the deck the airports 20-40 km away straddled, and the 00:15 gap): weight 0.2,
    // twice the camera's, so with both it leads the airports (each under 0.01). Used while the image was seen within the last 50 min.
    { const QJsonObject sat = satelliteCloud(lat, lon, cacheDir);
      const QDateTime seen = QDateTime::fromString(sat["seen_time"].toString(), Qt::ISODate);
      if (sat["ok"].toBool() && seen.isValid() && seen.secsTo(QDateTime::currentDateTimeUtc()) < 50 * 60) {
          const double wSat = 0.2, cs = sat["cover_15km"].toDouble();
          sw += wSat; sc += wSat * cs; if (!newest.isValid() || seen > newest) newest = seen;
          st.append(QJsonObject{{"id", "satellite"}, {"km", 0}, {"cover", cs}, {"raw", QString("Meteosat cloud mask %1: %2% within 5 km, %3% within 15 km, %4% within 30 km").arg(seen.toString("HH:mm"))
                                   .arg(std::round(sat["cover_5km"].toDouble() * 100)).arg(std::round(cs * 100)).arg(std::round(sat["cover_30km"].toDouble() * 100))}});
      } else st.append(QJsonObject{{"id", "satellite"}, {"error", sat["ok"].toBool() ? QString("image too old") : sat["error"].toString()}}); }
    if (sw <= 0) return {{"ok", false}, {"error", "no recent METAR within 60 km"}};
    const double obs = sc / sw * 100;   // % low/mid cover now

    if (hours && !hours->isEmpty()) {
        // models' own low+mid cover at the observation hour decides their weight (Gaussian, sigma 25 points), fading over ~3 h
        const Hour* ref = at(*hours, newest);
        QMap<QString, double> g;
        if (ref) for (auto it = ref->layers.constBegin(); it != ref->layers.constEnd(); ++it) {
            const double mc = 100 * (1 - (1 - it.value()[0] / 100) * (1 - it.value()[1] / 100)), z = (mc - obs) / 25;
            g[it.key()] = std::max(0.03, std::exp(-0.5 * z * z));
        }
        if (!g.isEmpty()) for (Hour& h : *hours) {
            const double lead = std::max(0.0, (h.utc.addSecs(1800).toSecsSinceEpoch() - newest.toSecsSinceEpoch()) / 3600.0);
            const double fade = std::exp(-lead / 3.0);
            if (fade < 0.05 || h.layers.isEmpty()) continue;
            double sw2 = 0, q = 0, lo = 0, mi = 0, hi = 0, tc = 0;
            for (auto it = h.layers.constBegin(); it != h.layers.constEnd(); ++it) {
                const double w = fade * g.value(it.key(), 1.0) + (1 - fade);
                Hour y = h; y.low = it.value()[0]; y.mid = it.value()[1]; y.high = it.value()[2];
                sw2 += w; q += w * quality(y); lo += w * y.low; mi += w * y.mid; hi += w * y.high; tc += w * it.value()[3];
            }
            if (sw2 <= 0) continue;
            h.qModel = h.quality;
            // persistence: the models' re-weighted low+mid cover is also pulled towards what is observed now (90% at lead 0, fading over ~3 h), since a cloud field
            // seen overhead now is a better guide to the next hour or two than any model; the layers are scaled and the quality follows
            Hour a = h; a.low = lo / sw2; a.mid = mi / sw2; a.high = hi / sw2;
            const double mc = 100 * (1 - (1 - a.low / 100) * (1 - a.mid / 100)), mc2 = mc + 0.9 * fade * (obs - mc), k = mc > 0.5 ? std::max(0.0, mc2) / mc : 1.0;
            Hour b = a; b.low = std::min(100.0, a.low * k); b.mid = std::min(100.0, a.mid * k);
            const double qa = quality(a), qb = quality(b);
            h.quality = std::max(0.0, std::min(1.0, qa > 0.01 ? (q / sw2) * qb / qa : qb));
            h.low = b.low; h.mid = b.mid; h.high = b.high; h.cloud = std::max(0.0, tc / sw2 + 0.9 * fade * (obs - tc / sw2)); /* the camera sees all cloud, so the total goes to it directly */ h.obsWeight = fade;
        }
    }
    return {{"ok", true}, {"cover_pct", std::round(obs)}, {"obs_time", newest.toString(Qt::ISODate)}, {"stations", st}};
}

QVector<QPair<QDateTime, double>> nowcast(double lat, double lon, int hours)
{
    QVector<QPair<QDateTime, double>> out;
    QUrl url("https://api.open-meteo.com/v1/forecast"); QUrlQuery q;
    q.addQueryItem("latitude", QString::number(lat, 'f', 4)); q.addQueryItem("longitude", QString::number(lon, 'f', 4));
    q.addQueryItem("minutely_15", "precipitation"); q.addQueryItem("forecast_minutely_15", QString::number(std::max(1, hours) * 4 + 4)); q.addQueryItem("timezone", "UTC");
    url.setQuery(q);
    QNetworkAccessManager nam; QNetworkReply* rep = nam.get(QNetworkRequest(url));
    QEventLoop loop; QTimer::singleShot(15000, &loop, &QEventLoop::quit); QObject::connect(rep, &QNetworkReply::finished, &loop, &QEventLoop::quit); loop.exec();
    if (rep->isFinished() && rep->error() == QNetworkReply::NoError) {
        const QJsonObject m = QJsonDocument::fromJson(rep->readAll()).object()["minutely_15"].toObject();
        const QJsonArray t = m["time"].toArray(), p = m["precipitation"].toArray();
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (int i = 0; i < t.size() && i < p.size(); ++i) {
            QDateTime d = QDateTime::fromString(t[i].toString(), "yyyy-MM-ddTHH:mm"); d.setTimeZone(QTimeZone::UTC);
            if (d >= now.addSecs(-900) && d <= now.addSecs(hours * 3600)) out.append({d, p[i].toDouble()});
        }
    } else rep->abort();
    rep->deleteLater();
    return out;
}

const Hour* at(const QVector<Hour>& hours, const QDateTime& utc)
{
    const Hour* best = nullptr; qint64 bestD = 1800 + 1;
    for (const Hour& h : hours) { const qint64 d = std::llabs(h.utc.secsTo(utc.toUTC())); if (d < bestD) { bestD = d; best = &h; } }
    return best;
}

}   // namespace Weather

namespace Weather {
QJsonObject allSkyNow(const QString& cacheDir, double sunAlt) { double c = 0; QDateTime t; return allSkyCover(cacheDir, &c, &t, sunAlt); }
}

// --- rain radar (RainViewer) ----------------------------------------------------------------------------------------------------------------------------------
namespace {
// an 8-bit RGB or RGBA, non-interlaced PNG (what the radar tiles are) to RGBA; Qt's gui module is not in this build
bool decodePngRgba(const QByteArray& d, int* w, int* h, std::vector<unsigned char>* out)
{
    if (d.size() < 33 || !d.startsWith("\x89PNG\r\n\x1a\n")) return false;
    auto be32 = [&](int i) { return (quint32(uchar(d[i])) << 24) | (quint32(uchar(d[i + 1])) << 16) | (quint32(uchar(d[i + 2])) << 8) | quint32(uchar(d[i + 3])); };
    int W = 0, H = 0, ctype = -1; QByteArray z;
    for (int i = 8; i + 12 <= d.size();) {
        const int n = int(be32(i)); const QByteArray t = d.mid(i + 4, 4);
        if (n < 0 || i + 12 + n > d.size()) return false;
        if (t == "IHDR") { W = int(be32(i + 8)); H = int(be32(i + 12)); if (uchar(d[i + 16]) != 8 || uchar(d[i + 20]) != 0) return false; ctype = uchar(d[i + 17]); if (uchar(d[i + 19]) != 0) return false; }
        else if (t == "IDAT") z += d.mid(i + 8, n);
        else if (t == "IEND") break;
        i += 12 + n;
    }
    const int bpp = ctype == 6 ? 4 : ctype == 2 ? 3 : 0;
    if (!bpp || W <= 0 || H <= 0 || W > 4096 || H > 4096) return false;
    const quint32 len = quint32(H) * (1 + quint32(W) * bpp);
    QByteArray pre(4, 0); pre[0] = char(len >> 24); pre[1] = char(len >> 16); pre[2] = char(len >> 8); pre[3] = char(len);
    const QByteArray raw = qUncompress(pre + z);
    if (quint32(raw.size()) != len) return false;
    const int stride = W * bpp; std::vector<unsigned char> img(size_t(H) * stride), prev(stride, 0);
    for (int y = 0; y < H; ++y) {
        const uchar f = uchar(raw[y * (stride + 1)]); const uchar* src = reinterpret_cast<const uchar*>(raw.constData()) + y * (stride + 1) + 1;
        unsigned char* row = img.data() + size_t(y) * stride;
        for (int x = 0; x < stride; ++x) {
            const int a = x >= bpp ? row[x - bpp] : 0, b = prev[x], c = x >= bpp ? prev[x - bpp] : 0;
            int v = src[x];
            switch (f) {
            case 0: break;
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: { const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c); v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c; break; }
            default: return false;
            }
            row[x] = uchar(v);
        }
        std::copy(row, row + stride, prev.begin());
    }
    out->resize(size_t(W) * H * 4);
    for (size_t i = 0; i < size_t(W) * H; ++i) for (int k = 0; k < 4; ++k) (*out)[i * 4 + k] = k < bpp ? img[i * bpp + k] : 255;
    *w = W; *h = H; return true;
}
// RainViewer's Universal Blue colours for rain, dBZ -10..95 (www.rainviewer.com/files/rainviewer_api_colors_table.csv)
struct UbColour { int dbz, r, g, b; };
const UbColour kUb[] = {{-10,0x63,0x61,0x59}, {-9,0x66,0x63,0x5a}, {-8,0x69,0x66,0x5c}, {-7,0x6c,0x68,0x5d}, {-6,0x6f,0x6b,0x5f}, {-5,0x72,0x6e,0x61}, {-4,0x75,0x70,0x62}, {-3,0x78,0x73,0x64}, {-2,0x7c,0x75,0x65}, {-1,0x7f,0x78,0x67}, {0,0x82,0x7b,0x69}, {1,0x85,0x7d,0x6a}, {2,0x88,0x80,0x6c}, {3,0x8b,0x82,0x6d}, {4,0x8e,0x85,0x6f}, {5,0x92,0x88,0x71}, {6,0x9e,0x93,0x75}, {7,0xaa,0x9e,0x79}, {8,0xb6,0xa9,0x7e}, {9,0xc2,0xb4,0x82}, {10,0xce,0xc0,0x87}, {11,0xd2,0xc4,0x8b}, {12,0xd6,0xc8,0x8f}, {13,0xda,0xcc,0x93}, {14,0xde,0xd0,0x97}, {15,0x88,0xdd,0xee}, {16,0x6c,0xd1,0xeb}, {17,0x51,0xc5,0xe8}, {18,0x36,0xba,0xe5}, {19,0x1b,0xae,0xe2}, {20,0x00,0xa3,0xe0}, {21,0x00,0x9a,0xd5}, {22,0x00,0x91,0xca}, {23,0x00,0x88,0xbf}, {24,0x00,0x7f,0xb4}, {25,0x00,0x77,0xaa}, {26,0x00,0x70,0xa3}, {27,0x00,0x69,0x9c}, {28,0x00,0x62,0x95}, {29,0x00,0x5b,0x8e}, {30,0x00,0x55,0x88}, {31,0x00,0x51,0x80}, {32,0x00,0x4e,0x78}, {33,0x00,0x4a,0x70}, {34,0x00,0x47,0x68}, {35,0xff,0xee,0x00}, {36,0xff,0xe0,0x00}, {37,0xff,0xd2,0x00}, {38,0xff,0xc5,0x00}, {39,0xff,0xb7,0x00}, {40,0xff,0xaa,0x00}, {41,0xff,0x9f,0x00}, {42,0xff,0x95,0x00}, {43,0xff,0x8b,0x00}, {44,0xff,0x81,0x00}, {45,0xff,0x44,0x00}, {46,0xf2,0x36,0x00}, {47,0xe6,0x28,0x00}, {48,0xd9,0x1b,0x00}, {49,0xcd,0x0d,0x00}, {50,0xc1,0x00,0x00}, {51,0xa8,0x00,0x00}, {52,0x8f,0x00,0x00}, {53,0x76,0x00,0x00}, {54,0x5d,0x00,0x00}, {55,0xff,0xaa,0xff}, {56,0xff,0x9f,0xff}, {57,0xff,0x95,0xff}, {58,0xff,0x8b,0xff}, {59,0xff,0x81,0xff}, {60,0xff,0x77,0xff}, {61,0xff,0x6c,0xff}, {62,0xff,0x62,0xff}, {63,0xff,0x58,0xff}, {64,0xff,0x4e,0xff}, {65,0xff,0xff,0xff}, {66,0xff,0xff,0xff}, {67,0xff,0xff,0xff}, {68,0xff,0xff,0xff}, {69,0xff,0xff,0xff}, {70,0xff,0xff,0xff}, {71,0xff,0xff,0xff}, {72,0xff,0xff,0xff}, {73,0xff,0xff,0xff}, {74,0xff,0xff,0xff}, {75,0x00,0xff,0x00}, {76,0x00,0xff,0x00}, {77,0x00,0xff,0x00}, {78,0x00,0xff,0x00}, {79,0x00,0xff,0x00}, {80,0x00,0xff,0x00}, {81,0x00,0xff,0x00}, {82,0x00,0xff,0x00}, {83,0x00,0xff,0x00}, {84,0x00,0xff,0x00}, {85,0x00,0xff,0x00}, {86,0x00,0xff,0x00}, {87,0x00,0xff,0x00}, {88,0x00,0xff,0x00}, {89,0x00,0xff,0x00}, {90,0x00,0xff,0x00}, {91,0x00,0xff,0x00}, {92,0x00,0xff,0x00}, {93,0x00,0xff,0x00}, {94,0x00,0xff,0x00}, {95,0x00,0xff,0x00}};
// rain rate (mm/h) of one radar pixel: the nearest table colour, then Marshall-Palmer; 0 for no echo, under 15 dBZ (0.3 mm/h), or a colour far from the table.
// Weak echo of 10-20 dBZ covers about a third of the area (drizzle, virga, clutter; 30 Dec 2026) and barely moves: it would inflate totals and pin the motion at zero.
double ubRate(const unsigned char* p)
{
    if (p[3] < 128) return 0;
    int best = 1 << 30, dbz = -99;
    for (const UbColour& c : kUb) { const int d = (p[0] - c.r) * (p[0] - c.r) + (p[1] - c.g) * (p[1] - c.g) + (p[2] - c.b) * (p[2] - c.b); if (d < best) { best = d; dbz = c.dbz; } }
    if (best > 300 || dbz < 15) return 0;
    return std::pow(std::pow(10.0, dbz / 10.0) / 200.0, 1 / 1.6);
}
struct RainGrid { int w = 0, h = 0; std::vector<float> r; qint64 time = 0; };
}   // namespace

namespace Weather {
QJsonObject radarRain(double lat, double lon, int aheadMin, double heavyMmh)
{
    static QHash<QString, RainGrid> cache;                                       // decoded frames by radar path (a published frame never changes)
    const int z = 7, n = 1 << z;
    const double la = lat * M_PI / 180;
    const double X = (lon + 180.0) / 360.0 * n * 256, Y = (1 - std::log(std::tan(la) + 1 / std::cos(la)) / M_PI) / 2 * n * 256;
    const int tx0 = int(X / 256) - 1, ty0 = int(Y / 256) - 1;                     // 3 x 3 tiles, the site's in the middle
    const double sx = X - tx0 * 256, sy = Y - ty0 * 256;                          // the site in the grid
    const double kmPx = 156543.03392 * std::cos(la) / n / 1000.0;
    QString err; QUrl lu("https://api.rainviewer.com/public/weather-maps.json");
    const QJsonObject list = QJsonDocument::fromJson(httpGet(lu, &err)).object();
    const QJsonArray past = list["radar"].toObject()["past"].toArray();
    if (!err.isEmpty() || past.size() < 4) return {{"ok", false}, {"error", err.isEmpty() ? QString("no radar frames") : "radar list: " + err}};
    auto grid = [&](const QJsonObject& f, QString* why) -> RainGrid {
        const QString path = list["host"].toString() + f["path"].toString();
        if (cache.contains(path)) return cache[path];
        RainGrid g; g.w = g.h = 768; g.r.assign(size_t(768) * 768, 0.f); g.time = qint64(f["time"].toDouble());
        for (int j = 0; j < 3; ++j) for (int i = 0; i < 3; ++i) {
            QString e; const QByteArray png = httpGet(QUrl(QString("%1/256/%2/%3/%4/2/0_0.png").arg(path).arg(z).arg(tx0 + i).arg(ty0 + j)), &e);
            int w = 0, h = 0; std::vector<unsigned char> px;
            if (!e.isEmpty() || !decodePngRgba(png, &w, &h, &px) || w != 256 || h != 256) { *why = e.isEmpty() ? QString("radar tile unreadable") : "radar tile: " + e; return RainGrid(); }
            for (int y = 0; y < 256; ++y) for (int x = 0; x < 256; ++x) g.r[size_t(j * 256 + y) * 768 + i * 256 + x] = float(ubRate(&px[(size_t(y) * 256 + x) * 4]));
        }
        if (cache.size() > 8) cache.clear();
        cache[path] = g; return g;
    };
    QString why;
    const RainGrid now = grid(past.last().toObject(), &why); if (now.r.empty()) return {{"ok", false}, {"error", why}};
    const RainGrid then = grid(past.at(past.size() - 7 >= 0 ? past.size() - 7 : 0).toObject(), &why); if (then.r.empty()) return {{"ok", false}, {"error", why}};
    const double dtMin = (now.time - then.time) / 60.0;
    // motion: the shift of the earlier frame's rain of 20 dBZ or more (0.65 mm/h: the weak, near-stationary echo left out) that best matches the newest,
    // on a 4 x 4 pixel (3 km) grid, up to 100 km/h
    const int B = 4, gw = 768 / B; std::vector<float> a(size_t(gw) * gw, 0.f), b(a);
    for (int y = 0; y < 768; ++y) for (int x = 0; x < 768; ++x) { a[size_t(y / B) * gw + x / B] += then.r[size_t(y) * 768 + x] > 0.6f; b[size_t(y / B) * gw + x / B] += now.r[size_t(y) * 768 + x] > 0.6f; }
    const int maxS = int(std::ceil(100.0 * dtMin / 60.0 / (kmPx * B)));
    { double ma = 0, mb = 0; for (size_t i = 0; i < a.size(); ++i) { ma += a[i]; mb += b[i]; } ma /= a.size(); mb /= b.size();   // without the means a small shift wins on overlap alone
      for (size_t i = 0; i < a.size(); ++i) { a[i] -= float(ma); b[i] -= float(mb); } }
    double bestC = -1e300; int bdx = 0, bdy = 0; double wet = 0; for (size_t y = 0; y < 768 * 768; ++y) wet += now.r[y] > 0.6f;
    if (wet < 50) return {{"ok", true}, {"frame_time", QDateTime::fromSecsSinceEpoch(now.time, QTimeZone::UTC).toString(Qt::ISODate)}, {"eta_min", -1}, {"total_mm", 0}, {"peak_mmh", 0},
                          {"heavy_min", 0}, {"rain_now_mmh", 0}, {"clear_after_min", -1}, {"note", "almost no rain within about 190 km"}};
    for (int dy = -maxS; dy <= maxS; ++dy) for (int dx = -maxS; dx <= maxS; ++dx) {
        double c = 0;
        for (int y = std::max(0, dy); y < std::min(gw, gw + dy); ++y) { const float* pa = &a[size_t(y - dy) * gw]; const float* pb = &b[size_t(y) * gw]; for (int x = std::max(0, dx); x < std::min(gw, gw + dx); ++x) c += pa[x - dx] * pb[x]; }
        if (c > bestC) { bestC = c; bdx = dx; bdy = dy; }
    }
    const double vx = bdx * B * kmPx / dtMin, vy = bdy * B * kmPx / dtMin;            // km a minute, image x east, y south
    const double speed = std::hypot(vx, vy) * 60, towards = std::fmod(std::atan2(vx, -vy) * 180 / M_PI + 360, 360);
    // the newest frame moved over the site: at t minutes ahead the site sees what is now at site - v t; on the track and 4 km either side
    const double ux = speed > 1 ? vx / std::hypot(vx, vy) : 0, uy = speed > 1 ? vy / std::hypot(vx, vy) : 0;
    QJsonObject worst; double worstScore = -1;
    for (const double off : {-4.0, 0.0, 4.0}) {
        double total = 0, peak = 0, heavy = 0; int eta = -1, lastWet = -1;
        for (int t = 0; t <= aheadMin; ++t) {
            const double px = sx - vx * t / kmPx - uy * off / kmPx, py = sy - vy * t / kmPx + ux * off / kmPx;
            if (px < 0 || py < 0 || px >= 768 || py >= 768) break;
            const double r = now.r[size_t(py) * 768 + size_t(px)];
            total += r / 60.0; peak = std::max(peak, r); if (r > heavyMmh) heavy += 1;
            if (r > 0) { if (eta < 0) eta = t; lastWet = t; }
        }
        const double score = total + heavy * 0.1;
        if (score > worstScore) { worstScore = score; worst = QJsonObject{{"eta_min", eta}, {"total_mm", std::round(total * 100) / 100}, {"peak_mmh", std::round(peak * 10) / 10},
                                                                       {"heavy_min", heavy}, {"clear_after_min", lastWet < 0 ? -1 : lastWet + 1}, {"track_offset_km", off}}; }
    }
    QJsonObject out = worst;
    out["ok"] = true; out["frame_time"] = QDateTime::fromSecsSinceEpoch(now.time, QTimeZone::UTC).toString(Qt::ISODate);
    out["speed_kmh"] = std::round(speed); out["towards_deg"] = std::round(towards); out["motion_minutes"] = dtMin;
    out["rain_now_mmh"] = std::round(now.r[size_t(sy) * 768 + size_t(sx)] * 10) / 10; out["ahead_min"] = aheadMin;
    out["age_min"] = std::round(QDateTime::fromSecsSinceEpoch(now.time, QTimeZone::UTC).secsTo(QDateTime::currentDateTimeUtc()) / 60.0);
    return out;
}
}   // namespace Weather
