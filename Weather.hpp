#pragma once

#include <QDateTime>
#include <array>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QVector>

/**
 * Hourly weather forecast for the observing site from the Open-Meteo API (https://open-meteo.com, free, no key, non-commercial use),
 * cached on disk so the planner does not query it more than about once an hour. Used by the planner to drop hours that are
 * forecast cloudy, wet or foggy.
 */
namespace Weather {

struct Hour {
    QDateTime utc;                                // start of the hour
    double cloud = 0, low = 0, mid = 0, high = 0; // cloud cover, %
    double precipProb = 0, precip = 0;            // % and mm
    double visibilityM = 1e5, humidity = 0, dew = 0, temp = 0, wind = 0, gust = 0;   // m, %, degC, degC, m/s, m/s
    double quality = 1;                           // 0 (hopeless) .. 1 (clear and dry), see quality(); with several models the mean of their qualities
    QMap<QString, double> models;                 // quality according to each forecast model (empty when only one was available)
    double qMin = 1, qMax = 1;                    // range of that spread
    QMap<QString, std::array<double, 4>> layers;  // each model's low/mid/high/total cloud, %
    double qModel = -1;                           // quality before the METAR nowcast was applied (-1: not adjusted)
    double obsWeight = 0;                         // 0..1 how much the nearby airport observations shaped this hour (fades over a few hours)
};

/// Fraction of the hour usable for imaging: low and mid cloud block, high cloud counts half, then rain chance, fog (visibility < 3 km),
/// dew risk (temperature within 1 degC of the dew point) and wind over 10 m/s each reduce it.
double quality(const Hour& h);

/// The cloud layers come from several models (Met Office, ECMWF, ECMWF AIFS, ICON, GFS, Meteo-France, KNMI) because single models disagree by 50 points or more
/// for a given hour; low/mid/high are their means, quality is the mean of the per-model qualities, models/qMin/qMax keep the spread.
/// Fetch (or read the cache of) the forecast for the next `days` days (1..16, counted from today 00:00 UTC). The full 16 days are always fetched and cached, so callers
/// asking for different ranges share one cache. maxAgeMin 0 forces a fresh request. On failure falls back to a cache of any age.
/// Returns {ok, source, fetched, cached, hours:[...]}; hours are also parsed into `out`.
QJsonObject fetch(double latDeg, double lonDeg, int days, int maxAgeMin, const QString& cacheDir, QVector<Hour>* out);

/// The hour containing `utc` (nearest hour start), or nullptr when the forecast does not cover it.
const Hour* at(const QVector<Hour>& hours, const QDateTime& utc);

/// Precipitation (mm) per 15 minutes for the next `hours` hours (Open-Meteo minutely_15; covers the UK), never cached. Empty on failure.
QVector<QPair<QDateTime, double>> nowcast(double latDeg, double lonDeg, int hours);

/// METAR nowcast: the latest reports from airports within about 60 km give the actual low/mid cloud cover now. Models whose current low/mid cover
/// is far from it are down-weighted, with the weight fading over about 3 hours, so the blend follows the models that are right today.
/// Applied automatically inside fetch(); this returns the observation used ({ok, cover, stations:[...], obs_time}) for display.
QJsonObject metarNowcast(double latDeg, double lonDeg, const QString& cacheDir, int maxAgeMin, QVector<Hour>* hours);

/// Satellite cloud fraction around the site from the EUMETSAT Meteosat (0 degree) cloud mask, every 15 min, free and keyless (view.eumetsat.int WMS layer msg_fes:clm, fetched
/// as a greyscale JPEG: cloud 255, clear land ~113, clear sea ~29). Meteosat scans south to north, so Cambridge is seen ~12 min after the image's nominal time; images appear
/// ~20 min after it. Checked against 3-4 Nov 2026: clear 18:45-19:45, a gap at 00:15 nominal (the telescope's clear frames 00:23-00:32), overcast otherwise.
/// Cached for 5 min in cacheDir/satellite_cloud.json. Returns {ok, image_time, seen_time, cover_5km, cover_15km, cover_30km} (0..1), or ok=false with an error.
/// The mask counts all cloud, thin cirrus included.
QJsonObject satelliteCloud(double latDeg, double lonDeg, const QString& cacheDir);

/// North Sea stratocumulus ("anticyclonic gloom"): high pressure with a light wind off the North Sea holds a moist layer under the inversion at 2000-6000 ft, fed all night
/// from the sea. The models clear it too readily (3 Nov 2026: all seven forecast 10-25% cloud for 00-03 UT, the airports reported overcast at 4000-4500 ft all night).
/// From the latest reports within 60 km: pattern = median pressure >= 1025 hPa, mean wind from 330..120 deg at <= 12 kt, and SCT or more based 2000-6000 ft at half the stations
/// or more (4 stations at least). Returns {ok, pattern, stations, pressure_hpa, wind_from_deg, wind_kt, sc_stations, base_ft, why}.
QJsonObject northSeaStratocumulus(double latDeg, double lonDeg, const QString& cacheDir);

/// Forecast gust (10 m) above which the rig should not be put out or left out: nearby houses funnel the wind at the site and a tripod blown over is a write-off
/// (22-23 Dec 2026: forecast gusts 13 m/s with 16 kt observed at Cambridge was a clear no). Kept low because the funnelled gusts exceed the 10 m open-site forecast.
constexpr double kGustLimitMs = 9.0;
/// Observed mean winds are turned into an estimated gust with this factor (Open-Meteo's gust/mean ratio here is about 1.9); METARs report gusts only when they are 10 kt over the mean.
constexpr double kGustFactor = 1.8;

/// Wind now from the airports within 60 km reporting in the last 90 min (the reports metarNowcast caches): {ok, stations, wind_kt (median mean), gust_kt (highest reported, or null),
/// gust_ms (the larger of the highest reported gust and median mean x kGustFactor), over_limit (gust_ms > kGustLimitMs), why}.
QJsonObject metarWind(double latDeg, double lonDeg, const QString& cacheDir);

QJsonObject toJson(const Hour& h);

/// Night cloud cover from an IoA all-sky frame (JPEG) taken at `utc`: the share of catalogue stars (V <= 3.5, altitude > 25 deg) seen at their predicted pixels.
/// The fisheye drifts a few pixels between nights, so each frame first re-centres it on the bright stars; a fit of 12 or more stars is kept in stateDir/allsky_offset.json
/// for frames that cannot fit (cloud). Returns {ok, cover, tested, visible, offset...}; ok=false with an error when the frame cannot be read or too few stars are up.
QJsonObject allSkyStars(const QByteArray& jpeg, const QDateTime& utc, const QString& stateDir, bool saveOffset);

/// The latest IoA all-sky frame judged now (fetched if over 5 min old): with the Sun below -15 deg allSkyStars' result, whose "stars" ([alt, az, seen] per tested star)
/// say where on the sky it is clear. ok=false when stale, in deep twilight, or unreadable.
QJsonObject allSkyNow(const QString& cacheDir, double sunAlt);

/// Rain heading for the site, from the RainViewer radar composite (the newest 10-minute frame and the one about 60 minutes before, zoom 7, ~0.75 km a pixel,
/// 3 x 3 tiles: about 190 km clear of the site every way). The colours are turned back into dBZ (RainViewer's published table for its Universal Blue scheme) and
/// rain rates (Marshall-Palmer, Z = 200 R^1.6; under 15 dBZ is no rain); the motion is the shift that best matches the two frames' rain; the newest frame is then
/// moved over the site along that motion for the next aheadMin minutes, on the track and 4 km either side (the worst of the three is reported).
/// Returns ok, frame_time, speed_kmh, towards_deg (where the rain is going), eta_min (first rain of 15 dBZ, 0.3 mm/h, or more; -1 none), total_mm, peak_mmh, heavy_min (minutes
/// over heavyMmh), rain_now_mmh, clear_after_min (when the last rain of the window has passed; -1 none). Frames are cached; a call fetches at most the new tiles.
QJsonObject radarRain(double lat, double lon, int aheadMin = 120, double heavyMmh = 1.0);

}   // namespace Weather
