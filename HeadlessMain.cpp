// OriginHeadless: the Celestron Origin control server and its command-line client in one executable that links no Qt GUI or Widgets code.
//
//   OriginHeadless serve --connect 192.168.1.195 [--daemon --pidfile F --log-file F]    run the server (foreground, or as a daemon)
//   OriginHeadless <command> [args]                                                       talk to the running server, print ONE JSON object
//   OriginHeadless commands                                                               machine-readable catalogue of every command
//
// Every command prints exactly one JSON object on stdout (progress goes to stderr) and exits 0 when "ok" is true, 1 when it is false, 2 on a usage error.
#include "ControlServer.hpp"
#include "DataDir.hpp"
#include "FocusAnalyzer.hpp"
#include "OriginBackend.hpp"
#include "Planner.hpp"
#include "GlareMap.hpp"
#include "Weather.hpp"
#include "FlatAnalyzer.hpp"
#include "Mail.hpp"
#include "Ephemeris.hpp"
#include "HostAlign.hpp"

#include <QCoreApplication>
#include <QSaveFile>
#include <atomic>
#include <thread>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDir>
#include <QProcess>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QTcpSocket>
#include <QTimeZone>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <random>
#include <cstdio>
#include <functional>

#ifdef Q_OS_UNIX
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

// ---------------------------------------------------------------- command table (drives parsing, help and the JSON catalogue)

struct Arg {
    QString name;          // long option name, or positional name
    QChar type;            // s string, i int, d double, b flag (true when present), n negated flag (--no-X gives key=false), o on|off, j JSON object text
    bool positional = false, required = false;
    QString def, help;
    QString key;           // JSON key sent to the server; defaults to name with '-' -> '_'
};
struct Cmd {
    QString name, group, help, server;   // server: control-server command that a plain pass-through sends; empty for orchestrated commands
    bool moves = false;                  // moves the mount, the focuser or the camera: only on the user's say-so
    bool offline = false;                // needs no running server
    QList<Arg> args;
};

Arg P(const QString& n, QChar t, const QString& help, bool req = true, const QString& key = QString()) { return {n, t, true, req, QString(), help, key}; }
Arg O(const QString& n, QChar t, const QString& help, const QString& def = QString(), const QString& key = QString()) { return {n, t, false, false, def, help, key}; }

QList<Arg> plannerArgs()
{
    return {O("date", 's', "local evening date YYYY-MM-DD (default: the night we are in)"), O("horizon", 's', "horizon JSON file (default: $ORIGIN_HORIZON or tools/horizon.json)"),
            O("min-alt", 'd', "flat horizon floor when there is no file, deg", "20"), O("sun-alt", 'd', "Sun altitude below which it is dark, deg", "-18"),
            O("moon-sep", 'd', "minimum Moon separation, deg", "30"), O("min-block", 'd', "shortest useful block, minutes", "45"), O("max-block", 'd', "longest time on one target, minutes", "60"), O("cluster-block", 'd', "longest (and shortest needed) time on a star cluster, minutes", "30"),
            O("step", 'd', "time step, minutes", "5"), O("sky-map", 'b', "also use the obstruction bins learned in <data dir>/sky_map.json"),
            O("lat", 'd', "site latitude, deg north", "52.2054"), O("lon", 'd', "site longitude, deg east", "0.1218"), O("top", 'i', "targets to list", "25"), O("text", 'b', "human-readable table instead of JSON"),
            O("boost", 's', "priority boosts, e.g. M1=5,M31=2 (added to ~/.config/origin/target_boost.json); a boosted target wins whenever it is observable"),
            O("novelty", 'o', "on|off prefer new and under-covered targets: less stacked exposure in <data dir>/stacks than its surface brightness needs (15 min for clusters up to 60 min for the faintest nebulae; sessions added up, copies left out) gains +4, more than that loses priority if imaged recently (-4 within 30 days, -5 within 3)", "on"),
            O("weather", 'o', "on|off drop hours the Open-Meteo forecast calls cloudy, wet or foggy (cached 1 h in the data dir; ignored if the request fails)", "on"),
            O("min-quality", 'd', "forecast quality 0..1 below which an hour is unobservable", "0.5"),
            O("planets", 's', "planets for the twilight windows, comma-separated, or none", "mercury,venus,mars,jupiter,saturn,moon"),
            O("planet-sun", 's', "the twilight window for planets: Sun altitude HIGH,LOW, deg (nautical twilight)", "-6,-12")};
}

const QList<Cmd>& commands()
{
    static const QList<Cmd> c = [] {
        QList<Cmd> v;
        auto pass = [&](const QString& name, const QString& group, const QString& help, const QString& server, QList<Arg> args = {}, bool moves = false) { v.append({name, group, help, server, moves, false, args}); };
        // --- server lifecycle
        v.append({"serve", "server", "Run the control server (listens on 127.0.0.1 only). Foreground by default; --daemon detaches. SIGTERM/SIGINT save the live stack and exit cleanly.", "", false, true,
                  {O("control-port", 'i', "TCP port to listen on (default 8765 or $ORIGIN_CONTROL_PORT)", "8765"), O("connect", 's', "telescope host to connect to at start-up"), O("telescope-port", 'i', "telescope port (default 80; other values are for simulators)", "80"), O("control-raw", 'b', "enable the 'send' raw-command passthrough"), O("no-cache", 'b', "disable the read-only response cache (default: status/mount/focuser/focus/analysis/sky-map replies are cached for 1-30 s)"),
                   O("daemon", 'b', "detach from the terminal (double fork; Unix)"), O("pidfile", 's', "write the PID here, refuse to start when it names a live process, remove on exit"),
                   O("log-file", 's', "append log lines here (default stderr; required in practice with --daemon)")}});
        v.append({"commands", "server", "Machine-readable catalogue of all commands, their arguments and which of them move the telescope.", "", false, true, {}});
        pass("ping", "server", "Check that the server answers.", "ping");
        pass("cache", "server", "Response-cache statistics (hits, misses, entries); --clear flushes it. Any query accepts fresh=true on the wire to bypass the cache.", "cache", {O("clear", 'b', "flush the cache")});
        pass("quit", "server", "Stop any sequence, save the live stack and shut the server down.", "quit");
        pass("connect", "server", "Connect the server to a telescope.", "connect", {P("host", 's', "telescope IP or host name"), O("telescope-port", 'i', "telescope port (default 80)", QString(), "port")});
        // --- state
        pass("status", "state", "Connection state, camera settings and the last TaskController/Focuser/Camera status messages.", "status");
        pass("mount", "state", "Mount status: RA/Dec, Alt/Az, tracking, goto state.", "mount_status");
        pass("focuser", "state", "Focuser position, travel limits, NeedAutoFocus.", "focuser_status");
        pass("focuser-settings", "state", "Focuser advanced settings.", "focuser_settings");
        pass("focuser-autofocus", "action", "Switch the firmware's own autofocus triggers on or off: after every goto, and on a temperature shift (the Celestron app's commands AutoFocusAfterGoto and AutoFocusOnTemperatureChange). Mosaics need --after-goto off: every visit is a goto. Prints the settings read back.", "focuser_autofocus",
             {O("after-goto", 'o', "on|off: autofocus after every goto", QString(), "after_goto"), O("temperature", 'o', "on|off: autofocus when the temperature shifts by the firmware's threshold", QString(), "temperature")});
        pass("focus", "state", "Last focus score (HFR, lower is better), optionally the newest N.", "focus_status", {O("history", 'i', "also return the newest N scores", "0")});
        pass("analysis", "state", "Latest per-frame sky analysis (verdict, transparency, stars), optionally history.", "analysis", {O("history", 'i', "also return the newest N records", "0")});
        pass("events", "state", "Event log since a timestamp.", "events", {O("since", 'd', "epoch ms; 0 = from the start", "0"), O("limit", 'i', "maximum events", "200")});
        pass("sky-map", "state", "Learned sky obstruction map.", "sky_map");
        pass("preview", "state", "Render the live stack to <data dir>/previews/live_preview.png without saving the stack (read-only; used by OriginWatch).", "preview");
        pass("stack", "state", "Live-stack summary; saves state and preview.png and returns the preview path.", "stack");
        // --- configuration
        pass("manual", "config", "Camera to manual exposure mode.", "manual");
        pass("auto", "config", "Camera to automatic exposure mode.", "auto");
        pass("set", "config", "Set camera exposure (s, minimum 1 us), ISO and binning. The telescope reverts these after slews and captures, so re-send them.", "set",
             {O("exposure", 'd', "seconds"), O("iso", 'i', "ISO"), O("binning", 'i', "binning")});
        pass("monitor", "config", "Site, black level, auto-stacking and the transparency floor of the sky monitor.", "monitor",
             {O("lat", 'd', "site latitude", QString(), "lat_deg"), O("lon", 'd', "site longitude", QString(), "lon_deg"), O("black-level", 'd', "sensor black level, ADU"),
              O("auto-stack", 'o', "on|off: stack accepted frames automatically"), O("min-transparency", 'd', "reject frames below this transparency (0..1)")});
        pass("target", "config", "Choose or read the live-stack target; resumes a saved stack of the same name unless --reset.", "target",
             {P("name", 's', "target name, e.g. M31 (omit to read the current one)", false), O("ra-hours", 'd', "J2000 RA hours"), O("dec-deg", 'd', "J2000 Dec degrees"), O("reset", 'b', "discard the saved stack")});
        // --- actions
        pass("snapshot", "action", "Take one frame, download it and report the path. With --exposure the values go straight into the capture request (without it the last values the camera confirmed are used, which lag a request behind a set).", "snapshot", {O("dir", 's', "output directory (default: data dir)"), O("timeout", 'i', "seconds", "30"), O("exposure", 'd', "seconds"), O("iso", 'i', "ISO", "800"), O("binning", 'i', "binning", "1")}, true);
        pass("goto", "action", "Slew to J2000 coordinates and wait for the mount to finish (the firmware then centres and autofocuses for about 50 s).", "goto",
             {P("ra-hours", 'd', "J2000 RA, hours 0..24", true, "ra_hours"), P("dec-deg", 'd', "J2000 Dec, degrees", true, "dec_deg"), O("timeout", 'i', "seconds", "180")}, true);
        pass("initialize", "action", "RunInitialize: the mount homes and aligns. Waits and reports the outcome.", "initialize",
             {O("lat", 'd', "site latitude", "52.2054", "lat_deg"), O("lon", 'd', "site longitude", "0.1218", "lon_deg"), O("tz", 's', "IANA time zone", "Europe/London", "timezone"),
              O("fake", 'b', "FakeInitialize"), O("no-wait", 'n', "return as soon as the telescope accepts", QString(), "wait"), O("timeout", 'i', "seconds", "300")}, true);
        pass("unpark", "action", "Raise the tube with the GUI's unpark (AltRate +9, no azimuth motion) until the telescope's tilt sensor reads --alt (default 60 deg), then stop. Does NOT initialise. Refuses to move without a fresh tilt reading; stops if the reading goes stale or after --timeout.", "unpark",
             {O("alt", 'd', "target tilt altitude, deg", "60", "alt_deg"), O("rate", 'i', "AltRate 1..9", "9"), O("timeout", 'i', "seconds", "90"), O("max-age", 'd', "oldest acceptable tilt reading, s", "5", "max_age")}, true);
        pass("solve", "action", "Plate solve (astrometry.net, -z2): take a snapshot (works before the mount has aligned) or use --file, and report RA/Dec, rotation, and the altitude/azimuth of the tube checked against the tilt sensor.", "solve",
             {O("file", 's', "solve this FITS file instead of taking a snapshot"), O("lat", 'd', "site latitude", "52.2054", "lat_deg"), O("lon", 'd', "site longitude", "0.1218", "lon_deg"),
              O("cpulimit", 'i', "seconds the solver may use", "60"), O("force", 'b', "run solve-field even if the frame statistics say it is hopeless"), O("exposure", 'd', "seconds for the snapshot (default: the camera's current setting)"), O("iso", 'i', "ISO for the snapshot"), O("binning", 'i', "binning for the snapshot"), O("index-dir", 's', "astrometry.net index files (default $ORIGIN_INDEX_DIR or ~/astrometry_indices)", QString(), "index_dir"), O("downsample", 'i', "solve-field -z", "2")}, true);
        pass("frame-stats", "analysis", "Statistics of one raw frame (a fresh snapshot, or --file): percentiles, histogram, saturated fraction, background, noise, star count, the sky rate in ADU/s above black (twilight brightness), a verdict (ok, too_bright, too_short, few_stars) and the exposure that would put the sky about 6000 ADU above black. Used by solve to skip hopeless frames.", "frame_stats",
             {O("file", 's', "analyse this FITS file instead of taking a snapshot"), O("exposure", 'd', "seconds for the snapshot"), O("iso", 'i', "ISO", "800"), O("binning", 'i', "binning", "1"), O("bins", 'i', "histogram bins (2-256)", "16"), O("max-exposure", 'd', "longest exposure to suggest, s", "6", "max_exposure"), O("target-adu", 'd', "sky level above black the suggested exposure should give, ADU", "6000", "target_adu")}, true);
        pass("focuser-move", "action", "Move the focuser to an absolute position (within travel limits and --max-step of the current one).", "focuser_move",
             {P("position", 'i', "absolute focuser position"), O("max-step", 'i', "largest allowed move", "3000"), O("timeout", 'i', "seconds", "60")}, true);
        pass("sequence", "action", "Unattended exposure loop inside the server: start, stop or status.", "sequence",
             {P("action", 's', "start | stop | status (default status)", false), O("exposure", 'd', "seconds"), O("iso", 'i', "ISO"), O("binning", 'i', "binning"), O("bad-limit", 'i', "bad frames before probing"),
              O("probe-s", 'd', "seconds between probes"), O("pipeline", 'o', "on|off overlap download with the next exposure"), O("early", 'o', "on|off request the next exposure early"),
              O("max-frames", 'i', "stop after N frames"), O("for-minutes", 'd', "stop after N minutes"), O("until-local", 's', "stop at local HH:MM"), O("reason", 's', "stop reason"),
              O("focus-pause", 'o', "on|off stop the sequence when the focus drifts, so that focus-sweep can be run (default off: only an event is recorded)"),
              O("focus-drift", 'd', "HFR ratio over the baseline that counts as drift", "1.15"), O("focus-baseline", 'd', "baseline HFR, full-resolution px (default: the first 8 good frames)"),
              O("focus-window", 'i', "frames in the rolling median", "8"),
              O("auto-exposure", 'o', "on|off re-choose the exposure after each good frame: the shortest of the field-rotation limit, half-full sky and read noise swamped (see Sequencer.hpp)"),
              O("min-exposure", 'd', "auto exposure: shortest, s", "2"), O("max-exposure", 'd', "auto exposure: longest, s", "60"),
              O("target-efficiency", 'd', "auto exposure: share of the noise variance that is sky (0.5-0.99)", "0.94"), O("lat", 'd', "site latitude for the rotation limit", "52.2054", "lat_deg")}, true);
        pass("filter", "action", "Declare the hand-inserted filter to the firmware (clear or nebula; there is no motor, it only affects exposure choices for plate solving and centring), or read the current setting when no name is given. Setting takes about 11 s.", "filter",
             {P("name", 's', "clear | nebula (default: just read)", false)});
        pass("cancel-capture", "action", "Cancel a capture the camera never finished (CancelImaging) and wait for the TaskController to leave SAMPLE_CAPTURE. Refuses while a sequence runs. No motion.", "cancel_capture",
             {O("wait", 'i', "seconds to wait for the telescope to report the capture ended", "20"), O("command", 's', "CancelImaging or AbortAll", "CancelImaging"), O("destination", 's', "TaskController, MountTaskController, Camera, ImageServer or System", "TaskController")}, true);
        pass("reboot", "action", "Reboot the telescope (Reboot to System): the recovery for a camera stuck in a capture. Accepted even mid-exposure; the telescope is off the network for about 25 s, the server reconnects by itself, and the mount comes back NOT aligned (initialize again). Refuses while a sequence runs.", "reboot",
             {O("reason", 's', "recorded in the event log", "requested")}, true);
        pass("send", "action", "Raw telescope command (server must run with --control-raw).", "send",
             {P("command", 's', "command name"), P("destination", 's', "destination, e.g. Camera"), O("params", 'j', "JSON object of parameters", "{}"), O("timeout", 'i', "seconds", "10")}, true);
        // --- orchestrated
        v.append({"focus-sweep", "action", "Move the focuser through positions around the current one, take frames, score the star HFR in-process and report the best position (restores the start unless --apply).", "", true, false,
                  {O("span", 'i', "steps either side of the current position", "600"), O("step", 'i', "step between positions", "100"), O("exposure", 'd', "seconds per frame", "4"), O("frames", 'i', "snapshots per position (median)", "3"),
                   O("dir", 's', "snapshot directory (default: temp)"), O("apply", 'b', "leave the focuser at the best position")}});
        v.append({"hostalign", "action", "Alignment, gotos, tracking and focus by the host, the PI.N.S. way: a fake initialisation, plate solves (short untracked frames at high ISO) fitted with a pointing model (base tilt, encoder zeros, flexure, cone), moves by alt/az gotos (sent as GotoRaDec) in the fake frame within the cable limit (timed rate slews in reserve), tracks handed to the firmware as TargetTrack paths, and a host V-curve focus fitted with a hyperbola. Actions: status, calibrate, goto, track, focus, neutral (cables hang straight here), reset. State in $ORIGIN_HOSTALIGN_DIR or ~/.config/origin (host_model.json, cordwrap.json). No clock cutoff: it is dark enough when frames plate-solve; the Sun must be below the horizon and no move aims within 30 deg of it.", "", true, false,
                  [] { QList<Arg> a = {P("action", 's', "status | calibrate | goto | track | focus | neutral | reset", false),
                            O("points", 'i', "calibrate: points on the golden spiral", "12"), O("wait", 'd', "calibrate: minutes to keep retrying the first solve while the sky is too bright", "0"), O("point-min-alt", 'd', "calibrate: lowest point, deg", "25"), O("point-max-alt", 'd', "calibrate: highest point, deg", "75"),
                            O("exposure", 'd', "seconds per frame (solves and focus): short, as the mount does not track (0.5 s trails at most ~5 px)", "0.5"), O("iso", 'i', "ISO (high, for the short frames)", "6400"),
                            O("name", 's', "goto/track: target key or name"), O("object", 's', "goto/track: an asteroid or comet loaded from DATA/spk (tools/fetch_spk.py), followed along its path"), O("ra-hours", 'd', "goto/track: RA, hours J2000"), O("dec-deg", 'd', "goto/track: Dec, deg J2000"),
                            O("max-alt", 'd', "goto/track: refuse to start on a target above this, deg (ORIGIN_HOSTALIGN_NO_ALT_LIMIT=1 lifts this and --track-max-alt)", "75"), O("track-max-alt", 'd', "track: once locked on, follow the target up to this altitude and no higher, deg", "80"), O("centre", 'b', "goto/track: re-aim up to 3 times until within --centre-within"), O("centre-within", 'd', "goto/track: centred when the frame is this close to the target, arcmin", "5"), O("minutes", 'd', "track: length of the TargetTrack path", "30"),
                            O("track-step", 'd', "track: seconds between path points", "30"),
                            O("capture", 'b', "track: take frames for the whole track, saved to <data dir>/hostalign/<target>_<time>/ with frames.jsonl; --check scores every so often"),
                            O("capture-minutes", 'd', "track --capture: stop capturing after this long (default: the track's --minutes)"),
                            O("frame-exposure", 'd', "track --capture: seconds per frame (short, as the object moves)", "10"), O("frame-iso", 'i', "track --capture: ISO (100-6400; high for a faint mover)", "3200"), O("check", 'i', "track: seconds between check solves (0: none)", "0"), O("checks", 'i', "track: how many check solves", "3"),
                            O("no-focus-preset", 'b', "calibrate: do not set the focuser from the focus-vs-temperature table first"), O("focus-step", 'i', "focus: focuser steps between positions (PI.N.S./NINA on the Origin: 50)", "50"), O("focus-steps", 'i', "focus: positions either side of the start (7: 15 points, as PI.N.S.)", "7"),
                            O("frames", 'i', "focus: frames per position (median HFR)", "1")};
                       return a + plannerArgs(); }()});
        v.append({"now", "planning", "Time, darkness, current target, minutes each candidate stays observable, and the planner's suggestion. Read-only.", "", false, false, plannerArgs()});
        {
            QList<Arg> a = {P("name", 's', "target key or name, e.g. M31"), O("exposure", 'd', "seconds to set after the slew", "10"), O("iso", 'i', "ISO to set after the slew", "800"),
                            O("not-before", 's', "\"dusk\" (Sun below -12 deg at the site) or a local HH:MM; refuse to slew earlier", "dusk")};
            v.append({"go", "planning", "Slew to a target that is observable now: set site and target, goto, wait for centring/autofocus, re-send exposure and ISO.", "", true, false, a + plannerArgs()});
        }
        v.append({"run", "planning", "UNATTENDED night supervisor: follows the plan, goes to a backup target on obstruction or prolonged cloud, refocuses on drift, parks at dawn (and on a rain forecast with --stop-for-rain). Needs --unattended (it slews); --dry-run only prints the plan.", "", true, false,
                  [] { QList<Arg> a = {O("unattended", 'b', "confirm that the supervisor may slew and run all night"), O("dry-run", 'b', "print the plan and backups, do nothing"),
                                       O("iso", 'i', "ISO for the frames (falls back once to 200 if the first frames are all rejected on a clear forecast)", "800"),
                                       O("max-exposure", 'd', "longest exposure, s: used for faint targets, 40% of it for the brightest, and further limited by field rotation for each block", "20"),
                                       O("cloud-patience", 'd', "minutes of cloud before going to a backup target", "10"), O("stop-for-rain", 'b', "park and end the night on a rain forecast (off by default: there is no dome, so parking keeps nothing dry, and the dew heater copes with light rain; rain is handled as cloud)"), O("give-up", 'd', "minutes of cloud on one block before moving to the next block", "60"),
                                       O("not-before", 's', "\"dusk\" (Sun below -12 deg at the site) or a local HH:MM; no slewing before this", "dusk"), O("connect", 's', "telescope host to reconnect to (default: the server's)"),
                                       O("mail", 'b', "e-mail a summary of the night when the run ends"),
                                       O("sky-ref", 'd', "minutes between sky reference hops on targets wider than the field (0: none): the same altitude, offset in azimuth either side, frames for the stacker's sky level", "0"),
                                       O("sky-ref-size", 'd', "sky reference hops on targets at least this big, arcmin (the field is 75 x 50)", "50"),
                                       O("rain-watch", 'o', "on|off: watch the rain radar (see Weather::radarRain) every 5 min of a block: mail a warning when rain over --rain-mm in total, or over --rain-rate mm/h for --rain-heavy minutes, is due within --rain-warn minutes; at --rain-stow minutes stop imaging and point the tube straight up with tracking off (the corrector is sealed; the fans and vents face the ground), and carry on once it has been dry 10 minutes", "on"),
                                       O("rain-mm", 'd', "rain watch: total over the next 2 hours worth acting on, mm (the dew heater copes with less)", "1"),
                                       O("rain-rate", 'd', "rain watch: rate that wets the corrector faster than the heater dries it, mm/h", "1"),
                                       O("rain-heavy", 'd', "rain watch: minutes over --rain-rate worth acting on", "10"),
                                       O("rain-warn", 'd', "rain watch: mail this many minutes before the rain", "45"),
                                       O("rain-stow", 'd', "rain watch: stop imaging and point straight up this many minutes before the rain", "10"),
                                       O("glow-ref", 'd', "minutes between glow hops (0: none): with the Moon up, a target with no moonless history whose frames read moon_glow gets one frame 2 deg away in each of 4 directions; their median is the sky without the target's glare, and moon glow is judged against that", "60"),
                                       O("twilight-planets", 'o', "on|off|dusk|dawn shoot the planets (see planets) in the twilight windows: at dusk from the start of the run until the Sun reaches the low end of --planet-sun (the survey follows), at dawn after the last block from the Sun at the low end until the high end (until -9 deg when dawn flats are pending)", "on"),
                                       O("twilight-survey", 'o', "on|off use the wait between the slew guard (Sun -12) and the first block (Sun -18) for the obstruction survey of tonight's places (see survey)", "on"),
                                       O("dark-sky-check", 'o', "on|off at the first block of a moonless night (Moon below -5 deg), at most every --dark-sky-every nights: ~6 min of 20 s frames on the places the glare map doubts (bright on one night only), low in the south and near the zenith, read against the dark baseline into the glare map (a place is glare once it is bright on two nights). Off by default since 2026-11-30: it holds up the first block", "off"),
                                       O("dark-sky-every", 'd', "nights between dark-sky checks", "6")};
                       QList<Arg> pa = plannerArgs();
                       for (Arg& x : pa) if (x.name == "min-quality") x.help += " (run default 0.2: the forecast is a soft prior, the sky monitor decides)";
                       return a + pa; }()});
        v.append({"allsky-stars", "planning", "Night cloud cover from an IoA all-sky camera frame by catalogue stars: the share of V <= 3.5 stars above 25 deg seen at their predicted pixels (75% or more reads as clear). For checking archived frames (allsky/ in the data directory); does not change the stored fisheye offset.", "", false, false,
                  {P("file", 's', "all-sky JPEG"), O("time", 's', "frame time, ISO UTC (default: from a yyyyMMdd_HHmm file name, plus 30 s)")}});
        v.append({"radar-rain", "planning", "Rain heading for the site from the RainViewer radar composite: its motion over the last hour, then the newest frame moved over the site (see Weather::radarRain): arrival, total mm and minutes over the heavy rate in the window.", "", false, false,
                  {O("lat", 'd', "site latitude, deg north", "52.2054"), O("lon", 'd', "site longitude, deg east", "0.1218"), O("ahead", 'i', "minutes ahead", "120"), O("heavy", 'd', "heavy rain rate, mm/h", "1")}});
        v.append({"sky-report", "planning", "Tell the forecast what the sky looks like now: percent of the sky covered by low/mid cloud (0 clear .. 100 overcast). Counts as an observation at the site (heavier than any airport METAR) for 90 minutes and steers the model blend; its influence fades over about 3 hours.", "", false, true,
                  {O("cover", 'd', "cloud cover now, percent")}});
        v.append({"survey", "action", "Twilight obstruction survey: while waiting for darkness, point at a sample of the places the night's plan will use (places the obstruction map has never seen first, then random) (block start, middle, end, backups), take a very short frame at each, and judge whether the view is blocked (trees, roofs) from the sky level and the spread of the frame. Needs an aligned mount and the Sun below --sun-limit. Records evidence in the learned obstruction map, writes survey_<night>.json and a picture per sample.",
                  "", true, false, [] { QList<Arg> a = {O("samples", 'i', "places to sample", "8"), O("target", 's', "instead of random places, sample this target's own track across its window tonight (e.g. M1)"), O("seed", 'i', "random seed for the order within equally-visited places (default: the night's date)"), O("sun-limit", 'd', "Sun altitude it must be below, deg", "-7"), O("max-minutes", 'd', "stop after this long", "35"),
                                                   O("dry-run", 'b', "list the sample points, do nothing"), O("iso", 'i', "ISO", "800")}; return a + plannerArgs(); }()});
        v.append({"sky-survey", "action", "Sky brightness survey: point at a fixed grid of places (near the zenith, four at 65 deg, eight at 45 deg; those under the horizon profile are left out), take a frame at each and measure the sky level and the stars. Reports each place's sky brightness relative to the darkest one (delta mag; 0 = darkest) and, with --zero-point, in mag/arcsec^2. The star count is a transparency hint. Needs an aligned mount, the Sun below --sun-limit and no unattended run. Writes sky_survey_<night>.json.",
                  "", true, false, [] { QList<Arg> a = {O("exposure", 'd', "starting exposure, s (adapted when the frame is too bright or too faint)", "5"), O("iso", 'i', "ISO", "800"), O("sun-limit", 'd', "Sun altitude it must be below, deg", "-15"), O("max-minutes", 'd', "stop after this long", "30"),
                                                   O("zero-point", 'd', "magnitude that gives 1 ADU/s at this ISO (instrument calibration; without it only relative values are reported)"), O("dry-run", 'b', "list the places, do nothing")}; return a + plannerArgs(); }()});
        v.append({"flats", "action", "Take flat frames of a uniformly lit sky (an overcast deck, or twilight near the zenith) at the pointing the tube has now and analyse them: vignetting, dust shadows, colour, gradient, noise. Adapts the exposure to put the sky --target-adu above black, writes master_flat_<tag>.fits and two pictures to <data dir>/flats/. Does not move the telescope. With --next-dawn the request is remembered and the unattended run takes them at dawn instead.",
                  "", true, false, {O("frames", 'i', "frames to take", "16"), O("iso", 'i', "ISO (use the ISO of the lights)", "800"), O("target-adu", 'd', "sky level above black to aim for, ADU", "20000"), O("max-exposure", 'd', "longest exposure, s", "2"), O("tag", 's', "name for the outputs (default: iso and time)"), O("no-keep", 'b', "delete the raw frames after the analysis"),
                                     O("next-dawn", 'b', "do not take them now: remember to take them at the end of the next unattended run that lasts until dawn (pointed 75 deg up away from the Sun, at the run's ISO unless --iso is given), then park; kept until they are taken"),
                                     O("cancel", 'b', "forget a --next-dawn request"), O("pending", 'b', "show the --next-dawn request, if any")}});
        v.append({"flat-analyze", "analysis", "Analyse existing raw flat frames (see flats): --dir with snapshot_*.fits, or --files a.fits,b.fits.", "", false, true,
                  {O("dir", 's', "directory of raw FITS flat frames"), O("files", 's', "comma-separated FITS files"), O("tag", 's', "name for the outputs", "analysis")}});
        v.append({"goto-altaz", "action", "Slew to a horizontal position by converting it to J2000 RA/Dec for the current time and using the ordinary goto (bounded by the mount's own limits). Needs an aligned (or fake-initialized) mount.", "", true, false,
                  {O("az", 'd', "azimuth, deg (0=N, 90=E, 180=S, 270=W)"), O("alt", 'd', "altitude, deg", "50"), O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218"), O("timeout", 'i', "seconds", "240")}});
        v.append({"body", "planning", "Where the Sun, Moon or a planet is: topocentric J2000 RA/Dec (what goto wants), altitude/azimuth, distance, elongation, phase, from JPL DE440 via CSPICE (there is no fallback for planets). With --hours, also altitude every --step minutes. This is the reference for planet coordinates.", "", false, true,
                  {P("name", 's', "sun, moon, mercury, venus, mars, jupiter, saturn, uranus, neptune or pluto (default: all)", false), O("hours", 'd', "also list altitude/azimuth over this many hours from now", "0"), O("step", 'i', "minutes between rows", "30"),
                   O("lat", 'd', "site latitude, deg north", "52.2054"), O("lon", 'd', "site longitude, deg east", "0.1218"), O("text", 'b', "one line per body instead of JSON")}});
        v.append({"goto-body", "action", "Slew to the Sun-free position of a Moon or planet now (topocentric J2000 from CSPICE) and report where it was aimed. Refuses below 20 deg altitude and the Sun (never point the telescope at the Sun).", "", true, false,
                  {P("name", 's', "moon, mercury, venus, mars, jupiter, saturn, uranus, neptune or pluto"), O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218"), O("timeout", 'i', "seconds", "240")}});
        v.append({"planets", "action", "Shoot the planets now (the run calls it in the twilight windows: see schedule's twilight_planets and run --twilight-planets): for each planet above 20 deg and the horizon profile, in the order the plan gives (the one that leaves first goes first), goto, find the exposure that puts the disc at about 40% of full scale without saturating (ISO 100 by default), take --frames frames for stacking, and for Jupiter and Saturn a few longer frames that show the moons. Frames go to <data dir>/planets/<night>/<planet>/. Needs an aligned mount; refuses the Sun and an unattended run.", "", true, false,
                  [] { QList<Arg> a = {O("names", 's', "planets to shoot, comma-separated (default: --planets, those up now)"), O("frames", 'i', "frames per planet at the disc exposure (cut short so each planet still up gets its share of --max-minutes)", "200"), O("iso", 'i', "ISO", "100"),
                                       O("moon-frames", 'i', "longer frames for the moons of Jupiter and Saturn (0: none)", "3"),
                                       O("dither", 'i', "re-point at the planet every this many frames (0: never), so the frames fall on different fractions of a pixel and a drizzled stack fills its finer grid (the mount tracks so steadily that 300 Saturn frames sat on the same sub-pixel, 30 Dec 2026; a goto lands within arcminutes, which is offset enough)", "10"), O("max-minutes", 'd', "stop starting new planets after this many minutes", "40"), O("dry-run", 'b', "list what would be shot, no motion"),
                                       O("measure", 's', "only measure this FITS frame as the exposure search does (peak, sky, position); no motion")};
                       return a + plannerArgs(); }()});
        v.append({"track", "action", "Follow an asteroid or comet (its SPK fetched with tools/fetch_spk.py) with a capture sequence: the telescope tracks the stars and is re-pointed by goto whenever the object has drifted --recentre of the field's short side. Logs every frame with the object's predicted position to DATA/track_<name>_<date>.jsonl (check with tools/track_check.py). Slews: refuses before Sun -12 deg, while an unattended run is active, uninitialised, or with the object under --min-alt. --dry-run lists the track and the re-pointings.", "", true, false,
                  {P("name", 's', "the object: its name, number or file name as in DATA/spk (e.g. 524522, zoozve, 363790)"), O("hours", 'd', "how long to follow it", "2"), O("exposure", 'd', "seconds per frame (keep the object's trail short)", "10"),
                   O("iso", 'i', "ISO", "800"), O("recentre", 'd', "re-point when the object has drifted this fraction of the field's short side (0.84 deg)", "0.25"), O("min-alt", 'd', "stop when the object is lower than this, deg", "30"),
                   O("firmware", 'b', "also give the mount the object's path (TrackMovingTarget with TargetTrack points) and let it follow; falls back to re-pointing if IsTrackingMovingTarget stays false"),
                   O("track-style", 's', "with --firmware: app (16 points 30-45 s ahead, as the Celestron app sends, re-sent every --refresh min) or long (the whole session)", "app"),
                   O("refresh", 'd', "minutes between re-sends of the app-style path", "5"), O("track-step", 'd', "minutes between points of the long path", "2"),
                   O("no-stack", 'b', "do not stack the frames"), O("not-before", 's', "\"dusk\" (Sun below -12) or a local HH:MM", "dusk"), O("dry-run", 'b', "list the track and the re-pointings; no motion"),
                   O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218")}});
        v.append({"mosaic", "action", "Cover an area bigger than the field: a grid of pointings over --width x --height deg around --ra-hours/--dec-deg, visited in turn for --visit minutes each (round robin, serpentine order) until --hours are up. The grid step is the square that stays inside the field at any rotation (0.84 deg / sqrt 2), so field rotation never leaves a hole; tools/canvas_stack.py builds the picture from the log DATA/mosaic_<name>_<date>.jsonl. Frames are analysed but not live-stacked. Slews: refuses before Sun -12 deg, while an unattended run is active (slot it in with 'extras add --kind mosaic') or uninitialised. --dry-run lists the grid.", "", true, false,
                  {O("name", 's', "a label for the log and the frames", "mosaic"), O("ra-hours", 'd', "centre RA, hours (J2000)"), O("dec-deg", 'd', "centre Dec, deg (J2000)"),
                   O("width", 'd', "extent east-west on the sky, deg", "2"), O("height", 'd', "extent north-south, deg", "1.5"), O("step", 'd', "grid step, deg (default: 0.84/sqrt 2 = 0.59, safe at any rotation)", "0.594"),
                   O("visit", 'd', "minutes per pointing per round", "3"), O("hours", 'd', "how long", "2"), O("max-exposure", 'd', "longest frame, s (field rotation may shorten it)", "20"),
                   O("iso", 'i', "ISO", "800"), O("min-alt", 'd', "skip pointings lower than this, deg", "30"), O("not-before", 's', "\"dusk\" (Sun below -12) or a local HH:MM", "dusk"),
                   O("dry-run", 'b', "list the grid; no motion"), O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218")}});
        v.append({"extras", "planning", "Sessions slotted into a night by hand (~/.config/origin/extras.json), which the unattended run starts when they fall due and resumes its plan afterwards: list, add, remove. A track extra runs 'track' with --options. Example: extras add --night 2026-11-03 --start dark --end 18:55 --object zoozve --options '{\"firmware\":true,\"exposure\":20}'", "", false, false,
                  {P("action", 's', "list (default), add or remove", false), O("night", 's', "the evening's date, YYYY-MM-DD"), O("start", 's', "local HH:MM, or \"dark\" (Sun below -12)", "dark"),
                   O("end", 's', "local HH:MM: the session ends then (and is dropped if it has not started)"), O("kind", 's', "what to run", "track"), O("object", 's', "for track: the object (as in DATA/spk)"),
                   O("options", 's', "JSON object of options for the kind, e.g. {\"firmware\":true,\"exposure\":20}"), O("id", 's', "identifier (default <object>_<night>); remove needs it")}});
        v.append({"forecast-accuracy", "planning", "How good the weather forecast has been: compares the archived dusk forecast of each night with the frames the sequencer took (usable fraction per hour). Writes forecast_accuracy.csv/.json in the data dir; reports bias (positive = the sky was better than forecast).", "", false, true, {}});
        v.append({"autorun", "planning", "Dusk launcher for cron (every 5 minutes): once per night, if the telescope is out and reachable, starts the daemon, connects, initializes the mount if needed and starts 'run --unattended --mail' in the background. Does nothing (quietly) when the telescope does not answer, when nothing is observable, when rain is forecast (with --stop-for-rain), or when ~/.config/origin/autorun.off exists. Slews the telescope: only schedule it if that is wanted.", "", true, false,
                  [] { QList<Arg> a = {O("telescope", 's', "telescope host", "192.168.1.195"), O("stop-for-rain", 'b', "do not launch on a rain forecast, and pass --stop-for-rain to the run (off by default)"), O("start-after", 's', "\"dusk\" (autorun begins when the Sun is below --probe-sun-alt; the run itself waits for -12 deg) or a local HH:MM; never act before this", "dusk"), O("probe-sun-alt", 'd', "Sun altitude below which autorun starts: raises the tube, probes with plate solves (exposure scaled to the sky brightness) and initializes; the run still waits for -12", "-7"), O("stop-before-dawn", 'd', "minutes before the end of darkness after which no run is started", "60"),
                                       O("glow-ref", 'd', "passed to the run: minutes between glow hops (see run; 0: none)", "60"),
                                       O("sky-ref", 'd', "passed to the run: minutes between sky reference hops on targets wider than the field (frames of blank sky at the same altitude either side; 0: none, the default since 2026-11-30: a hop stops the stacking)", "0"),
                                       O("dry-run", 'b', "say what would be done, do nothing"), O("init-fallback", 'o', "off | fake-init: after a failed initialize, fake-initialize, goto sky on the other side of the meridian and retry (UNTESTED on the real mount; off by default)", "off"), O("ignore-time", 'b', "skip the evening/dawn time gates (testing)"), O("no-mail", 'b', "send no e-mails (testing)"), O("iso", 'i', "ISO for the run", "800"), O("max-exposure", 'd', "longest exposure for the run, s", "20")};
                       return a + plannerArgs(); }()});
        v.append({"park", "planning", "Save the stack and slew to Polaris (safe park).", "", true, false, {}});
        v.append({"schedule", "planning", "Plan one night: observable windows against the local horizon, Sun and Moon, plus a greedy one-target-at-a-time plan.", "", false, true, plannerArgs()});
        v.append({"weather", "planning", "Hourly forecast for the site from Open-Meteo: cloud low/mid/high, rain chance, visibility, dew point, wind and a 0..1 imaging quality per hour (cached 1 h; --fresh bypasses).", "", false, true,
                  {O("hours", 'i', "hours to list from now", "24"), O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218"), O("text", 'b', "one line per hour instead of JSON")}});
        v.append({"backup", "planning", "Backup targets when cloud covers the current one: observable now, far from it in the sky, with the longest remaining window and the field-rotation exposure limit. Read-only; the supervisor decides whether to goto.", "", false, true,
                  [] { QList<Arg> a = {O("name", 's', "current target key or name (default: the server's target, else the mount's pointing)"), O("min-sep", 'd', "minimum separation from the current pointing, deg", "40"),
                                       O("count", 'i', "backups to return", "3"), O("min-left", 'd', "minimum minutes the backup stays observable", "45"), O("avoid", 's', "comma-separated target keys already tried")};
                       return a + plannerArgs(); }()});
        v.append({"briefing", "planning", "The two e-mails: --kind dusk (worth putting out tonight?) or night (safe to leave out at 22:00?); --auto sends whichever is due now, once (for cron every 5 minutes); --send mails it (Microsoft Graph, see mail-login). Always saved to <data dir>/briefings/.", "", false, true,
                  [] { QList<Arg> a = {O("kind", 's', "dusk | night"), O("auto", 'b', "send the briefing that is due now, if not already sent tonight"), O("send", 'b', "e-mail it"), O("to", 's', "recipient (default: mail.conf)"),
                                       O("night-at", 's', "local time of the safety e-mail", "22:00"), O("dusk-offset", 'd', "minutes after sunset for the dusk e-mail", "0")};
                       return a + plannerArgs(); }()});
        v.append({"mail-login", "planning", "One-time Microsoft sign-in for the briefing e-mails (OAuth device-code flow: prints a code and a URL; needs ~/.config/origin/mail.conf).", "", false, true, {}});
        v.append({"mail-test", "planning", "Send a test e-mail through the same route.", "", false, true, {O("to", 's', "recipient (default: mail.conf)")}});
        v.append({"moon", "planning", "Moonrise, moonset, transit, illumination and phase (and sunrise/sunset) for each of the next days, from JPL DE440 via CSPICE when available (else a low-precision series; the reply says which).", "", false, true,
                  {O("date", 's', "first local date YYYY-MM-DD (default: today)"), O("days", 'i', "number of days", "7"), O("lat", 'd', "site latitude, deg north", "52.2054"), O("lon", 'd', "site longitude, deg east", "0.1218"),
                   O("time-zone", 's', "IANA time zone for the output", "Europe/London"), O("text", 'b', "one line per day instead of JSON")}});
        v.append({"fieldrot", "planning", "Field-rotation limit on exposure time for an alt-az mount, for a target over the next hours.", "", false, true,
                  {P("ra-hours", 'd', "J2000 RA, hours", true, "ra_hours"), P("dec-deg", 'd', "J2000 Dec, degrees", true, "dec_deg"), O("tol", 'd', "allowed corner trail, px", "2"), O("hours", 'd', "hours to cover", "8"),
                   O("lat", 'd', "site latitude", "52.2054"), O("lon", 'd', "site longitude", "0.1218")}});
        return v;
    }();
    return c;
}

QJsonObject catalogue()
{
    QJsonArray cs;
    for (const Cmd& c : commands()) {
        QJsonArray as;
        for (const Arg& a : c.args) {
            static const QHash<QChar, QString> tn = {{'s', "string"}, {'i', "integer"}, {'d', "number"}, {'b', "flag"}, {'n', "flag"}, {'o', "on|off"}, {'j', "json"}};
            as.append(QJsonObject{{"name", a.name}, {"type", tn.value(a.type)}, {"positional", a.positional}, {"required", a.required}, {"default", a.def.isEmpty() ? QJsonValue() : QJsonValue(a.def)}, {"help", a.help}});
        }
        cs.append(QJsonObject{{"name", c.name}, {"group", c.group}, {"summary", c.help}, {"moves_hardware", c.moves}, {"needs_server", !c.offline}, {"args", as}});
    }
    return QJsonObject{{"ok", true}, {"program", "OriginHeadless"},
        {"usage", "OriginHeadless [--port N] [--pretty] <command> [positional args] [--option value ...]"},
        {"global_options", QJsonArray{"--port N (control port, default 8765 or $ORIGIN_CONTROL_PORT)", "--pretty (indented JSON)", "--fresh (bypass the server's response cache for this query)"}},
        {"conventions", QJsonArray{"stdout is exactly one JSON object", "progress and warnings go to stderr", "exit code 0 = ok:true, 1 = ok:false, 2 = usage error",
                                   "commands with moves_hardware=true move the mount, focuser or camera: run them only when the user has asked for it",
                                   "coordinates are J2000: RA in hours, Dec in degrees", "start the server first: OriginHeadless serve --connect <telescope host>"}},
        {"commands", cs}};
}

// ---------------------------------------------------------------- parsing

struct Parsed { QVariantMap v; QString error; };

Parsed parseArgs(const Cmd& c, const QStringList& rest)
{
    Parsed p; int pos = 0;
    QList<Arg> positionals; for (const Arg& a : c.args) if (a.positional) positionals.append(a);
    for (int i = 0; i < rest.size(); ++i) {
        QString t = rest[i];
        if (t.startsWith("--") && t.size() > 2) {
            QString name = t.mid(2), val; bool hasVal = false;
            const int eq = name.indexOf('=');
            if (eq > 0) { val = name.mid(eq + 1); name = name.left(eq); hasVal = true; }
            const Arg* a = nullptr; for (const Arg& x : c.args) if (!x.positional && x.name == name) a = &x;
            if (!a) { p.error = "unknown option --" + name + " for " + c.name; return p; }
            if (a->type == 'b' || a->type == 'n') { p.v[a->name] = true; continue; }
            if (!hasVal) { if (i + 1 >= rest.size()) { p.error = "--" + name + " needs a value"; return p; } val = rest[++i]; }
            p.v[a->name] = val;
        } else if (pos < positionals.size()) {
            p.v[positionals[pos++].name] = t;
        } else if (t.startsWith("-") && t.size() > 1 && !t[1].isDigit() && t[1] != '.') {
            p.error = "unknown option " + t; return p;     // a bare negative number is a value, not an option
        } else { p.error = "unexpected argument " + t; return p; }
    }
    for (const Arg& a : positionals) if (a.required && !p.v.contains(a.name)) { p.error = "missing <" + a.name + ">"; return p; }
    for (const Arg& a : c.args) {                       // validate types now, so the server never sees junk
        if (!p.v.contains(a.name)) continue;
        bool ok = true; const QString s = p.v[a.name].toString();
        if (a.type == 'i') s.toInt(&ok); else if (a.type == 'd') s.toDouble(&ok);
        else if (a.type == 'o') ok = (s == "on" || s == "off");
        else if (a.type == 'j') ok = QJsonDocument::fromJson(s.toUtf8()).isObject();
        if (!ok) { p.error = QString("bad value '%1' for %2 (expected %3)").arg(s, a.name, QString(a.type)); return p; }
    }
    return p;
}

QJsonValue typed(const Arg& a, const QVariant& v)
{
    const QString s = v.toString();
    switch (a.type.toLatin1()) {
    case 'i': return s.toInt(); case 'd': return s.toDouble(); case 'b': return true; case 'n': return false;
    case 'o': return s == "on"; case 'j': return QJsonDocument::fromJson(s.toUtf8()).object(); default: return s;
    }
}
QString keyOf(const Arg& a) { return a.key.isEmpty() ? QString(a.name).replace('-', '_') : a.key; }

double num(const Parsed& p, const Cmd& c, const QString& name)
{
    if (p.v.contains(name)) return p.v[name].toDouble();
    for (const Arg& a : c.args) if (a.name == name) return a.def.toDouble();
    return 0;
}
QString str(const Parsed& p, const QString& name, const QString& def = QString()) { return p.v.contains(name) ? p.v[name].toString() : def; }

// ---------------------------------------------------------------- client

int g_port = 8765;
bool g_fresh = false;

QJsonObject call(const QJsonObject& reqIn, int timeoutMs = 120000)
{
    QJsonObject req = reqIn; if (g_fresh) req["fresh"] = true;
    QTcpSocket s; s.connectToHost("127.0.0.1", quint16(g_port));
    if (!s.waitForConnected(3000))
        return {{"ok", false}, {"error", QString("cannot connect to the control server on 127.0.0.1:%1 (%2); start it with: OriginHeadless serve --connect <telescope host>").arg(g_port).arg(s.errorString())}};
    s.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + "\n"); s.waitForBytesWritten(3000);
    QByteArray buf; QElapsedTimer t; t.start();
    while (!buf.endsWith('\n') && t.elapsed() < timeoutMs) { if (s.waitForReadyRead(500)) buf += s.readAll(); else if (s.state() != QAbstractSocket::ConnectedState) break; }
    if (!buf.endsWith('\n')) return {{"ok", false}, {"error", "no reply from the control server (timed out or connection closed)"}};
    return QJsonDocument::fromJson(buf).object();
}
QJsonObject call(const QString& cmd, QJsonObject extra = {}, int timeoutMs = 120000) { extra["cmd"] = cmd; return call(extra, timeoutMs); }
// Is the telescope initialised for precise gotos? The mount's IsAligned is not enough: a failed initialize can leave IsAligned true with one alignment reference
// while the TaskController still says IsReady false and rejects GotoRaDec ("not yet initialized"; 30 Oct 2026, after a reboot, the run launched on that and failed at its first goto).
// IsReady is the firmware's own flag; it turned true on 29 Oct only when an initialize succeeded.
bool initialised()
{
    if (!call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject()["IsAligned"].toBool()) return false;
    const QJsonObject tc = call("status", {{"fresh", true}}, 10000)["last"].toObject()["TaskController/GetStatus"].toObject();
    return tc["IsReady"].toBool();
}
void note(const QJsonObject& o) { std::fprintf(stderr, "%s\n", QJsonDocument(o).toJson(QJsonDocument::Compact).constData()); std::fflush(stderr); }
void sleepMs(int ms) { QThread::msleep(ms); }

bool pidAlive(qint64 pid);
// Start the daemon when it does not answer; one that is alive but silent (hung) is stopped first, since a second one cannot take the port or the telescope's client slot.
// Refuses while the GUI app runs. Returns "" when the daemon answers.
QString startDaemon(const QString& host)
{
    if (call("ping", {}, 3000)["ok"].toBool()) return QString();
    QProcess pg; pg.start("pgrep", {"-x", "CelestronOrigin"}); pg.waitForFinished(3000);
    if (pg.exitCode() == 0) return "CelestronOrigin (the GUI app) is running; not starting a second instance";
    const QString dir = QDir::homePath() + "/.cache"; QDir().mkpath(dir);
    QFile pf(dir + "/origin-daemon.pid");
    const qint64 old = pf.open(QIODevice::ReadOnly) ? QString(pf.readAll()).trimmed().toLongLong() : 0;
    if (old > 0 && pidAlive(old)) {
        ::kill(pid_t(old), SIGTERM);
        for (int i = 0; i < 20 && pidAlive(old); ++i) sleepMs(500);
        if (pidAlive(old)) ::kill(pid_t(old), SIGKILL);
        sleepMs(1000);
    }
    QProcess d; d.setProgram(QCoreApplication::applicationFilePath());
    d.setArguments({"serve", "--daemon", "--control-port", QString::number(g_port), "--connect", host, "--pidfile", dir + "/origin-daemon.pid", "--log-file", dir + "/origin-daemon.log"});
    d.start(); d.waitForFinished(10000);
    for (int i = 0; i < 10; ++i) { sleepMs(1000); if (call("ping", {}, 3000)["ok"].toBool()) return QString(); }
    return "could not start the daemon (see ~/.cache/origin-daemon.log)";
}

// The tilt the tube needs to see over the trees whichever way it faces (the azimuth is unknown before an alignment): 5 deg above the highest point of the horizon
// profile, so 45 deg with tools/horizon.json's 40 deg tree line to the north. A failed initialize can leave the tube below it (37 deg into the trees, 30 Oct 2026).
double treeClearDeg()
{
    static const double v = [] {
        double hi = 40;
        QFile f(Planner::defaultHorizonFile());
        if (f.open(QIODevice::ReadOnly)) { hi = 0; for (const QJsonValue& p : QJsonDocument::fromJson(f.readAll()).object()["points"].toArray()) hi = std::max(hi, p.toArray().at(1).toDouble()); }
        return std::max(hi, 20.0) + 5;
    }();
    return v;
}

// Raise the tube when the tilt sensor says it is below the tree line (the GUI's unpark: up to about 60 deg). {ok, raised, tilt_alt_deg, ...}; ok without raising when already high
// or the sensor gives no reading.
QJsonObject raiseTubeIfLow()
{
    const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000);
    if (!ms.contains("tilt_alt_deg") || ms["tilt_alt_deg"].toDouble() >= treeClearDeg()) return {{"ok", true}, {"raised", false}, {"tilt_alt_deg", ms["tilt_alt_deg"]}};
    QJsonObject u = call("unpark", {}, 150000);
    u["raised"] = u["ok"].toBool(); u["start_tilt_deg"] = ms["tilt_alt_deg"]; u["need_deg"] = treeClearDeg();
    return u;
}

// After an initialize: IsReady turns true the moment it completes, alongside the reply (18:41:30 on 30 Oct), so give the status up to 16 s to catch up
bool waitInitialised()
{
    for (int k = 0; k < 8; ++k) { if (initialised()) return true; sleepMs(2000); }
    return initialised();
}

// An initialize that failed for want of stars (cloud, twilight, or the tube looking into the trees) is weather, not a fault; anything else is the telescope's
bool starFailure(const QJsonObject& r)
{
    const QString s = r["error"].toString() + " " + r["summary"].toString();
    return s.contains("enough stars", Qt::CaseInsensitive) || s.contains("identify the field of view", Qt::CaseInsensitive);
}
QJsonObject failure(const QString& m) { return {{"ok", false}, {"error", m}}; }

// Telescope identity: the daemon reports the connected telescope's serial number (FactoryCalibrationController GetSerialNumber) in status "serial";
// unattended commands that move the telescope (autorun, run, extras, survey, skysurvey) only do so when it matches ~/.config/origin/telescope_serial
// exactly (the real Origin answers "140020", the simulator "OTU140020"). "" = this is the expected telescope, else why the command refuses.
QString telescopeIdentityProblem()
{
    const QString path = QDir::homePath() + "/.config/origin/telescope_serial";
    QString serial;
    for (int i = 0; i < 10 && serial.isEmpty(); ++i) {       // asked on connect; allow a few seconds for the answer after a fresh connect
        const QJsonObject st = call("status", {}, 10000);
        if (!st["connected"].toBool()) return "the daemon is not connected to the telescope";
        serial = st["serial"].toString();
        if (serial.isEmpty()) QThread::msleep(1000);
    }
    if (serial.isEmpty()) return "the telescope has not reported its serial number (FactoryCalibrationController GetSerialNumber); refusing to move a telescope that cannot be identified";
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString("no expected telescope serial in %1; the connected telescope reports \"%2\": if this is your telescope, write that serial to the file").arg(path, serial);
    const QString want = QString::fromUtf8(f.readAll()).trimmed();
    if (want.isEmpty()) return QString("%1 is empty; the connected telescope reports \"%2\"").arg(path, serial);
    if (serial != want) return QString("the connected telescope reports serial \"%1\", not the expected \"%2\" (%3); refusing to move it").arg(serial, want, path);
    return "";
}

QJsonObject g_wx;                                   // forecast source/age/errors of the last plannerOptions() call
Planner::Options plannerOptions(const Parsed& p, const Cmd& c)
{
    Planner::Options o;
    if (p.v.contains("date")) o.date = QDate::fromString(str(p, "date"), Qt::ISODate);
    o.site.latDeg = num(p, c, "lat"); o.site.lonDeg = num(p, c, "lon");
    o.horizonFile = p.v.contains("horizon") ? str(p, "horizon") : Planner::defaultHorizonFile();
    // the learned obstruction and glare bins are always used by the unattended commands (run, autorun, survey); for the others they are opt-in
    if (p.v.contains("sky-map") || c.name == "run" || c.name == "autorun" || c.name == "survey") o.skyMapFile = originDataDir() + "/sky_map.json";
    o.minAlt = num(p, c, "min-alt"); o.sunAlt = num(p, c, "sun-alt"); o.moonSep = num(p, c, "moon-sep");
    { const QString pl = str(p, "planets", "mercury,venus,mars,jupiter,saturn,moon").toLower(); o.planets = pl == "none" ? QStringList() : pl.split(',', Qt::SkipEmptyParts);
      for (QString& x : o.planets) x = x.trimmed();
      const QStringList ps = str(p, "planet-sun", "-6,-12").split(','); if (ps.size() == 2) { o.planetSunHigh = ps[0].toDouble(); o.planetSunLow = ps[1].toDouble(); } }
    o.minBlockMin = num(p, c, "min-block"); o.maxBlockMin = num(p, c, "max-block"); o.clusterBlockMin = num(p, c, "cluster-block"); o.stepMin = num(p, c, "step"); o.top = int(num(p, c, "top"));
    Planner::setStacksDir(str(p, "novelty", "on") == "off" ? QString() : originDataDir() + "/stacks");     // prefer targets not imaged before
    {   // wish list: ~/.config/origin/target_boost.json {"M1": 5} and/or --boost M1=5,M31=2
        QMap<QString, int> boosts; QMap<QString, double> maxMoon;
        QFile bf(QDir::homePath() + "/.config/origin/target_boost.json");
        // a value is a number, or {"boost": N, "max_moon": 0.3}: then the boost counts only while the Moon is down or at most that fraction lit (the planner checks every
        // step, so the dark hours after moonset count on a half-lit night), and a faint target waits for them instead of winning under the Moon
        if (bf.open(QIODevice::ReadOnly)) {
            const QJsonObject b = QJsonDocument::fromJson(bf.readAll()).object();
            for (auto it = b.begin(); it != b.end(); ++it) {
                if (!it.value().isObject()) { boosts[it.key()] = it.value().toInt(); continue; }
                const QJsonObject e = it.value().toObject();
                if (e.contains("max_moon")) maxMoon[it.key()] = e["max_moon"].toDouble();
                boosts[it.key()] = e["boost"].toInt();
            }
        }
        if (p.v.contains("boost")) for (const QString& kv : str(p, "boost").split(',', Qt::SkipEmptyParts)) { const QStringList a = kv.split('='); if (a.size() == 2) boosts[a[0].trimmed()] = a[1].toInt(); }
        Planner::setBoosts(boosts, maxMoon);
    }
    {   // tonight's "not this one" list (OriginWatch's Tasks tab): ~/.config/origin/target_skip.json {"night": "YYYY-MM-DD", "skip": ["M27"]}; another night's list is ignored
        QFile sf(QDir::homePath() + "/.config/origin/target_skip.json");
        if (sf.open(QIODevice::ReadOnly)) {
            const QJsonObject j = QJsonDocument::fromJson(sf.readAll()).object();
            if (j["night"].toString() == Planner::currentNightDate(o.timeZone).toString(Qt::ISODate))
                for (const QJsonValue& v : j["skip"].toArray()) { const QString id = Planner::catalogueId(v.toString()); o.skip << (id.isEmpty() ? v.toString().toUpper() : id); }
        }
    }
    g_wx = QJsonObject();
    if (str(p, "weather", "on") != "off") {
        o.minQuality = num(p, c, "min-quality");
        QJsonObject r = Weather::fetch(o.site.latDeg, o.site.lonDeg, 7, g_fresh ? 0 : 60, originDataDir(), &o.weather);
        r.remove("hours"); g_wx = r;                                           // keep the planner usable when the forecast cannot be had
        if (!r["ok"].toBool()) o.weather.clear();
    }
    return o;
}
QDateTime parseZ(const QString& s)
{
    QDateTime t = QDateTime::fromString(s, "yyyy-MM-ddTHH:mm:ssZ");
    if (t.isValid()) t.setTimeZone(QTimeZone::UTC);
    return t;
}

QJsonObject cmdSchedule(const Parsed& p, const Cmd& c)
{
    QJsonObject s = Planner::schedule(plannerOptions(p, c));
    if (!g_wx.isEmpty()) s["forecast"] = g_wx;
    if (p.v.contains("text")) s["text"] = Planner::scheduleText(s, int(num(p, c, "top")));
    else { QJsonArray t = s["targets"].toArray(), cut; for (int i = 0; i < t.size() && i < int(num(p, c, "top")); ++i) cut.append(t[i]); s["targets"] = cut; }
    return s;
}

QJsonObject cmdWeather(const Parsed& p, const Cmd& c)
{
    QVector<Weather::Hour> hrs;
    QJsonObject r = Weather::fetch(num(p, c, "lat"), num(p, c, "lon"), 7, g_fresh ? 0 : 60, originDataDir(), &hrs);
    if (!r["ok"].toBool()) return r;
    const QDateTime from = QDateTime::currentDateTimeUtc().addSecs(-1800), to = from.addSecs(3600 * int(num(p, c, "hours")));
    QJsonArray out; QString text;
    for (const Weather::Hour& h : hrs) {
        if (h.utc < from || h.utc > to) continue;
        out.append(Weather::toJson(h));
        text += QString("%1Z  cloud %2% (low %3 mid %4 high %5)  rain %6% %7mm  vis %8 km  T %9 dew %10  wind %11 m/s  quality %12\n").arg(h.utc.toString("MM-dd HH:mm")).arg(h.cloud, 3, 'f', 0)
                    .arg(h.low, 3, 'f', 0).arg(h.mid, 3, 'f', 0).arg(h.high, 3, 'f', 0).arg(h.precipProb, 3, 'f', 0).arg(h.precip, 0, 'f', 1).arg(h.visibilityM / 1000, 0, 'f', 0)
                    .arg(h.temp, 0, 'f', 1).arg(h.dew, 0, 'f', 1).arg(h.wind, 0, 'f', 1).arg(h.quality, 0, 'f', 2);
    }
    r["hours"] = out;
    if (p.v.contains("text")) r["text"] = text;
    return r;
}

QJsonObject cmdMoon(const Parsed& p, const Cmd& c)
{
    const QString zoneId = str(p, "time-zone", "Europe/London"); const QTimeZone zone(zoneId.toUtf8());
    if (!zone.isValid()) return failure("unknown time zone " + zoneId);
    const Astro::Site site{num(p, c, "lat"), num(p, c, "lon")};
    QDate d = p.v.contains("date") ? QDate::fromString(str(p, "date"), Qt::ISODate) : QDateTime::currentDateTimeUtc().toTimeZone(zone).date();
    if (!d.isValid()) return failure("date must be YYYY-MM-DD");
    auto local = [&](const QJsonValue& v) { if (v.isNull() || v.isUndefined()) return QString("--:--:--"); return parseZ(v.toString()).toTimeZone(zone).toString("HH:mm:ss"); };
    QJsonArray days; QString text, eph;
    for (int i = 0; i < int(num(p, c, "days")); ++i, d = d.addDays(1)) {
        const QJsonObject r = Planner::sunMoonDay(d, site, zoneId); eph = r["ephemeris"].toString();
        days.append(r);
        text += QString("%1  moonrise %2  moonset %3  transit %4 (alt %5)  %6% %7   sunrise %8 sunset %9\n").arg(d.toString("ddd dd MMM"), local(r["moonrise"]), local(r["moonset"]),
                    local(r["moon_transit"].toObject()["time"]), QString::number(r["moon_transit"].toObject()["alt_deg"].toDouble(), 'f', 0)).arg(int(r["moon_illumination"].toDouble() * 100 + 0.5)).arg(r["moon_phase"].toString(), local(r["sunrise"]), local(r["sunset"]));
    }
    QJsonObject out{{"ok", true}, {"ephemeris", eph}, {"time_zone", zoneId}, {"site", QJsonObject{{"lat_deg", site.latDeg}, {"lon_deg", site.lonDeg}}}, {"days", days}};
    if (p.v.contains("text")) out["text"] = text;
    return out;
}

QJsonObject cmdBackup(const Parsed& p, const Cmd& c)
{
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    double ra = 0, dec = 0; QString from;
    QString name = str(p, "name");
    if (name.isEmpty()) { const QJsonObject tc = call("target", {}, 5000); if (tc["ok"].toBool()) name = tc["target"].toString(); }
    if (!name.isEmpty()) {
        Planner::Options all = o; all.weather.clear();                      // look the target up whatever the forecast says
        const QJsonObject t = Planner::findTarget(all, name);
        if (t["ok"].toBool()) { ra = t["ra_hours"].toDouble(); dec = t["dec_deg"].toDouble(); from = t["key"].toString(); }
    }
    if (from.isEmpty()) {
        const QJsonObject m = call("mount_status", {}, 10000);
        if (!m["ok"].toBool()) return failure("current target unknown: pass --name, or start the server so that the mount's pointing can be read");
        ra = m["mount"].toObject()["Ra"].toDouble() * 12 / M_PI; dec = m["mount"].toObject()["Dec"].toDouble() * 180 / M_PI; from = "mount pointing";
    }
    const QStringList avoid = str(p, "avoid").split(',', Qt::SkipEmptyParts);
    QJsonObject r = Planner::backupTargets(o, ra, dec, QDateTime::currentDateTimeUtc(), num(p, c, "min-sep"), int(num(p, c, "count")), num(p, c, "min-left"), avoid);
    if (r["ok"].toBool()) r["current"] = from;
    if (!g_wx.isEmpty()) r["forecast"] = g_wx;
    return r;
}


// ---------------------------------------------------------------------------------------------------------------------------------------
// Forecast track record. The dusk forecast for each night is archived (<data dir>/forecasts/<night>.json, the first one saved between sunset-1h and
// 22:00, i.e. what the decision to put the telescope out is based on). It is compared hour by hour with what the sequencer measured that night
// (sequence_<date>.jsonl: 'clear'/'hazy' frames are usable, 'cloudy'/'patchy' are not; 'unreadable' and obstruction frames say nothing about the sky),
// weighted by the time each frame covers so sparse probing in cloud does not flatter the forecast. Results: forecast_accuracy.csv (one row per hour)
// and forecast_accuracy.json (summary). Positive bias = the forecast was too pessimistic.
// ---------------------------------------------------------------------------------------------------------------------------------------
void archiveForecast(const QString& night, const QJsonArray& hours)
{
    const QString dir = originDataDir() + "/forecasts"; QDir().mkpath(dir);
    QFile f(dir + "/" + night + ".json");
    if (f.exists() || hours.isEmpty()) return;
    if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(QJsonObject{{"night", night}, {"saved", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"hours", hours}}).toJson());
}

QJsonObject forecastAccuracy()
{
    const QString dir = originDataDir();
    QJsonArray rows; QStringList csv{"night,hour_utc,forecast_quality,cloud_low,cloud_mid,cloud_high,observed_usable,covered_min"};
    QJsonArray nights;
    for (const QFileInfo& fi : QDir(dir + "/forecasts").entryInfoList({"*.json"}, QDir::Files, QDir::Name)) {
        QFile ff(fi.absoluteFilePath()); if (!ff.open(QIODevice::ReadOnly)) continue;
        const QJsonObject fc = QJsonDocument::fromJson(ff.readAll()).object(); const QString night = fc["night"].toString();
        const QDate d0 = QDate::fromString(night, Qt::ISODate); if (!d0.isValid()) continue;
        struct Fr { QDateTime t; bool good; }; QList<Fr> frames;
        for (const QDate& d : {d0, d0.addDays(1)}) {
            QFile sf(dir + "/sequence_" + d.toString("yyyyMMdd") + ".jsonl"); if (!sf.open(QIODevice::ReadOnly)) continue;
            while (!sf.atEnd()) {
                const QJsonObject o = QJsonDocument::fromJson(sf.readLine()).object(); const QString v = o["verdict"].toString();
                if (v == "unreadable" || v.isEmpty() || o["cause"].toString() == "obstruction") continue;
                QDateTime t = QDateTime::fromString(o["time"].toString(), Qt::ISODateWithMs); if (!t.isValid()) continue;
                frames.append({t.toUTC(), v == "clear" || v == "hazy" || v == "moon_glow" || v == "twilight"});
            }
        }
        std::sort(frames.begin(), frames.end(), [](const Fr& a, const Fr& b) { return a.t < b.t; });
        QMap<qint64, QPair<double, double>> perHour;                                   // hour start (epoch s) -> {good s, bad s}
        for (int i = 0; i < frames.size(); ++i) {
            const double w = i + 1 < frames.size() ? std::min<double>(frames[i].t.secsTo(frames[i + 1].t), 600.0) : 30.0;
            const qint64 hs = frames[i].t.toSecsSinceEpoch() / 3600 * 3600;
            (frames[i].good ? perHour[hs].first : perHour[hs].second) += w;
        }
        int used = 0;
        for (const QJsonValue& hv : fc["hours"].toArray()) {
            const QJsonObject h = hv.toObject(); const QDateTime a = parseZ(h["utc"].toString().left(19) + "Z");
            const auto it = perHour.constFind(a.toSecsSinceEpoch()); if (it == perHour.constEnd()) continue;
            const double cov = it->first + it->second; if (cov < 900) continue;       // at least 15 minutes of evidence
            const double obs = it->first / cov;
            rows.append(QJsonObject{{"night", night}, {"hour_utc", a.toString("HH:mm")}, {"forecast", h.contains("q_model") ? h["q_model"] : h["quality"]}, {"observed", std::round(obs * 100) / 100}, {"covered_min", int(cov / 60)}, {"models", h["models"]}});
            csv << QString("%1,%2,%3,%4,%5,%6,%7,%8").arg(night, a.toString(Qt::ISODate)).arg((h.contains("q_model") ? h["q_model"] : h["quality"]).toDouble()).arg(h["low"].toDouble()).arg(h["mid"].toDouble()).arg(h["high"].toDouble()).arg(obs, 0, 'f', 2).arg(int(cov / 60));
            ++used;
        }
        nights.append(QJsonObject{{"night", night}, {"hours_compared", used}});
    }
    int n = 0, poor = 0, poorUsable = 0, good = 0, goodUsable = 0; double sp = 0, so = 0, ae = 0;
    QMap<QString, QVector<QPair<double, double>>> perModel;                          // model -> (forecast, observed)

    for (const QJsonValue& v : rows) {
        const QJsonObject r = v.toObject(); const double f = r["forecast"].toDouble(), o = r["observed"].toDouble();
        ++n; sp += f; so += o; ae += std::abs(o - f);
        const QJsonObject mo = r["models"].toObject(); for (auto it = mo.constBegin(); it != mo.constEnd(); ++it) perModel[it.key()].append({it.value().toDouble(), o});
        if (f < 0.5) { ++poor; if (o >= 0.5) ++poorUsable; } else { ++good; if (o >= 0.5) ++goodUsable; }
    }
    QFile cf(dir + "/forecast_accuracy.csv"); if (cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) cf.write((csv.join("\n") + "\n").toUtf8());
    QJsonObject r{{"ok", true}, {"hours_compared", n}, {"nights", nights}, {"hours_forecast_poor", poor}, {"poor_but_usable", poorUsable}, {"hours_forecast_good", good}, {"good_and_usable", goodUsable}};
    if (n) { r["mean_forecast"] = std::round(sp / n * 100) / 100; r["mean_observed"] = std::round(so / n * 100) / 100; r["bias_pessimism"] = std::round((so - sp) / n * 100) / 100; r["mean_abs_error"] = std::round(ae / n * 100) / 100; }
    QList<QJsonObject> byModelL;
    for (auto it = perModel.constBegin(); it != perModel.constEnd(); ++it) {
        double mf = 0, mo2 = 0, mae = 0; for (const auto& pr : it.value()) { mf += pr.first; mo2 += pr.second; mae += std::abs(pr.second - pr.first); }
        const int k = it.value().size();
        byModelL.append(QJsonObject{{"model", it.key()}, {"hours", k}, {"mean_abs_error", std::round(mae / k * 100) / 100}, {"bias_pessimism", std::round((mo2 - mf) / k * 100) / 100}});
    }
    std::sort(byModelL.begin(), byModelL.end(), [](const QJsonObject& a, const QJsonObject& b) { return a["mean_abs_error"].toDouble() < b["mean_abs_error"].toDouble(); });
    QJsonArray byModel; for (const QJsonObject& m : byModelL) byModel.append(m);
    if (!byModel.isEmpty()) r["by_model_best_first"] = byModel;
    r["note"] = "only hours with at least 15 minutes of frames count, and those are mostly hours when we chose to shoot; positive bias_pessimism means the sky was better than forecast";
    QFile jf(dir + "/forecast_accuracy.json"); if (jf.open(QIODevice::WriteOnly | QIODevice::Truncate)) jf.write(QJsonDocument(QJsonObject{{"summary", r}, {"hours", rows}}).toJson());
    r["hours"] = rows;
    return r;
}

QString trackRecordLine(const QJsonObject& a)
{
    const int n = a["hours_compared"].toInt();
    if (n < 8) return QString("Forecast track record: only %1 observed hour(s) compared so far; too few to say how reliable the forecast is here (the dusk forecast is archived each night and compared with the frames the telescope takes).").arg(n);
    QString s = QString("Forecast track record (%1 observed hours over %2 night(s)): the sky was on average %3 %4 than forecast (mean forecast quality %5, observed usable fraction %6).")
                    .arg(n).arg(a["nights"].toArray().size()).arg(std::abs(a["bias_pessimism"].toDouble()), 0, 'f', 2).arg(a["bias_pessimism"].toDouble() >= 0 ? "better" : "worse").arg(a["mean_forecast"].toDouble(), 0, 'f', 2).arg(a["mean_observed"].toDouble(), 0, 'f', 2);
    if (a["hours_forecast_poor"].toInt() > 0) s += QString(" Of %1 hours forecast poor, %2 were actually usable.").arg(a["hours_forecast_poor"].toInt()).arg(a["poor_but_usable"].toInt());
    const QJsonArray bm = a["by_model_best_first"].toArray();
    if (!bm.isEmpty()) s += QString(" Closest model so far: %1 (mean error %2).").arg(bm[0].toObject()["model"].toString()).arg(bm[0].toObject()["mean_abs_error"].toDouble(), 0, 'f', 2);
    if (a["hours_forecast_good"].toInt() > 0) s += QString(" Of %1 hours forecast good, %2 were.").arg(a["hours_forecast_good"].toInt()).arg(a["good_and_usable"].toInt());
    return s;
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// briefing: the two e-mails. "dusk" (at sunset): is it worth putting the telescope out tonight? "night" (22:00): is it safe to put it out for the night?
// Both always saved to <data dir>/briefings/; sent with --send (Microsoft Graph, see Mail.hpp). --auto decides which one is due now and whether it was already
// sent (<data dir>/briefings_sent.json), so a cron entry every 5 minutes is all the scheduling there is.
// ---------------------------------------------------------------------------------------------------------------------------------------
QJsonObject cmdBriefing(const Parsed& p, const Cmd& c)
{
    g_fresh = true;                                                                  // always a fresh forecast
    Planner::Options o = plannerOptions(p, c); if (!p.v.contains("date")) o.date = Planner::currentNightDate(o.timeZone);
    const QTimeZone zone(o.timeZone.toUtf8());
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QString night = o.date.toString(Qt::ISODate);
    const QJsonObject sm = Planner::sunMoonDay(o.date, o.site, o.timeZone);
    const QJsonObject S = Planner::schedule(o);
    if (!S["ok"].toBool()) return S;
    auto loc = [&](const QDateTime& t) { return t.toTimeZone(zone).toString("HH:mm"); };
    auto locJ = [&](const QJsonValue& v) { return v.isNull() || v.isUndefined() ? QString("--:--") : loc(parseZ(v.toString())); };
    const QDateTime sunset = parseZ(sm["sunset"].toString()), darkStart = parseZ(S["dark_start"].toString()), darkEnd = parseZ(S["dark_end"].toString());
    { const QStringList nh0 = str(p, "night-at", "22:00").split(':');
      const QDateTime cutoff = QDateTime(o.date, QTime(nh0.value(0).toInt(), nh0.value(1).toInt()), zone).toUTC();
      if (now >= sunset.addSecs(-3600) && now <= std::max(cutoff, darkStart)) archiveForecast(night, S["weather"].toObject()["hours"].toArray()); }

    // which briefing
    QString kind = str(p, "kind");
    QJsonObject sent; { QFile f(originDataDir() + "/briefings_sent.json"); if (f.open(QIODevice::ReadOnly)) sent = QJsonDocument::fromJson(f.readAll()).object(); }
    const QStringList nh = str(p, "night-at", "22:00").split(':');
    const QDateTime nightAt = QDateTime(now.toTimeZone(zone).date().addDays(now.toTimeZone(zone).time().hour() < 12 ? -1 : 0), QTime(nh.value(0).toInt(), nh.value(1).toInt()), zone).toUTC();
    if (p.v.contains("auto")) {
        const QDateTime duskAt = sunset.addSecs(int(num(p, c, "dusk-offset")) * 60);
        if (now >= duskAt && now < darkEnd && !sent.contains(night + "_dusk") && now < nightAt) kind = "dusk";
        else if (now >= nightAt && now < nightAt.addSecs(90 * 60) && now < darkEnd && !sent.contains(night + "_night")) kind = "night";
        else return {{"ok", true}, {"due", false}, {"night", night}, {"note", "no briefing due now"}};
    }
    if (kind != "dusk" && kind != "night") return failure("--kind dusk|night (or --auto)");

    // forecast hours with gusts, and the next hours of rain at 15-minute resolution
    QVector<Weather::Hour> hrs; const QJsonObject fr = Weather::fetch(o.site.latDeg, o.site.lonDeg, 3, 0, originDataDir(), &hrs);
    const QJsonObject wx = S["weather"].toObject();
    // wind: houses funnel it at the site and a tripod blown over is a write-off, so forecast gusts over Weather::kGustLimitMs (now to dawn) or an airport estimate over it keep the rig in
    double gustMax = 0; QString gustFrom, gustTo, calmFrom;
    for (const Weather::Hour& h : hrs) {
        if (h.utc.addSecs(3600) <= now || h.utc >= darkEnd) continue;
        gustMax = std::max(gustMax, h.gust);
        if (h.gust > Weather::kGustLimitMs) { if (gustFrom.isEmpty()) gustFrom = loc(h.utc); gustTo = loc(h.utc.addSecs(3600)); calmFrom.clear(); }
        else if (!gustFrom.isEmpty() && calmFrom.isEmpty()) calmFrom = loc(h.utc);
    }
    const QJsonObject mw = Weather::metarWind(o.site.latDeg, o.site.lonDeg, originDataDir());
    const bool windy = !gustFrom.isEmpty() || mw["over_limit"].toBool();
    const QString windLine = QString("Wind: forecast gusts up to %1 m/s (%2 mph) before dawn%3; limit %4 m/s (%5 mph), set low because the houses funnel the wind and a fall would be a write-off.%6%7\n")
                                 .arg(gustMax, 0, 'f', 0).arg(gustMax * 2.237, 0, 'f', 0).arg(gustFrom.isEmpty() ? QString() : ", over the limit " + gustFrom + "-" + gustTo)
                                 .arg(Weather::kGustLimitMs, 0, 'f', 0).arg(Weather::kGustLimitMs * 2.237, 0, 'f', 0)
                                 .arg(mw["ok"].toBool() ? " Airports now: " + mw["why"].toString() + (mw["over_limit"].toBool() ? " (over the limit)." : ".") : QString())
                                 .arg(!calmFrom.isEmpty() && !mw["over_limit"].toBool() ? " Forecast below the limit from " + calmFrom + "." : QString());
    QString subject, body;
    const QString title = QDateTime(o.date, QTime(12, 0), zone).toString("dddd d MMMM");
    const QString moonLine = QString("Moon: %1, %2% lit; rises %3, sets %4 (%5)").arg(sm["moon_phase"].toString()).arg(int(sm["moon_illumination"].toDouble() * 100 + 0.5)).arg(locJ(sm["moonrise"]), locJ(sm["moonset"]),
                                  Ephemeris::description().startsWith("JPL") ? "JPL DE440" : "approximate");
    const QString footer = QString("\n--\nForecast: %1 (fetched %2Z). Quality is 0..1: low and mid cloud block, high cloud counts half, cut for rain, fog, dew risk and wind; windows need >= %3.\n%4\nSent by OriginHeadless briefing (%5).\n")
                               .arg(fr["source"].toString(), fr["fetched"].toString().mid(11, 5)).arg(o.minQuality).arg(moonLine, kind);

    if (kind == "dusk") {
        // usable windows = runs of forecast hours (inside the dark) with quality >= min
        struct Win { QDateTime a, b; double q = 0; int n = 0; };
        QList<Win> wins; Win cur; bool open = false;
        for (const QJsonValue& hv : wx["hours"].toArray()) {
            const QJsonObject h = hv.toObject(); const QDateTime a = parseZ(h["utc"].toString().left(19) + "Z");
            const QDateTime from = std::max(a, std::max(darkStart, now)), to = std::min(a.addSecs(3600), darkEnd);
            if (to <= from) continue;
            if (h["quality"].toDouble() >= o.minQuality) { if (!open) { cur = Win(); cur.a = from; open = true; } cur.b = to; cur.q += h["quality"].toDouble(); ++cur.n; }
            else if (open) { wins.append(cur); open = false; }
        }
        if (open) wins.append(cur);
        int best = 0, total = 0; for (const Win& w : wins) { const int m = int(w.a.secsTo(w.b) / 60); total += m; best = std::max(best, m); }
        // rain while it would be out (now to dawn), judged as the 22:00 briefing does: >= 50% or >= 0.2 mm keeps it in, >= 25% is a risk. Parking does not keep the rain off.
        double maxProb = 0; QString wetFrom, riskFrom, riskTo; QDateTime lastWet;
        for (const QJsonValue& hv : wx["hours"].toArray()) {
            const QJsonObject h = hv.toObject(); const QDateTime a = parseZ(h["utc"].toString().left(19) + "Z");
            if (a.addSecs(3600) <= now || a >= darkEnd) continue;
            const double pr = h["precip_prob"].toDouble(), mm = h["precip_mm"].toDouble();
            maxProb = std::max(maxProb, pr);
            if (pr >= 50 || mm >= 0.2) { if (wetFrom.isEmpty()) wetFrom = loc(a); lastWet = a.addSecs(3600); }
            if (pr >= 25 || mm >= 0.2) { if (riskFrom.isEmpty()) riskFrom = loc(a); riskTo = loc(a.addSecs(3600)); if (!lastWet.isValid() || a.addSecs(3600) > lastWet) lastWet = a.addSecs(3600); }
        }
        const bool wet = !wetFrom.isEmpty(), risky = !wet && !riskFrom.isEmpty();
        int afterRain = 0; for (const Win& w : wins) if (lastWet.isValid() && w.a >= lastWet) afterRain += int(w.a.secsTo(w.b) / 60);
        // North Sea stratocumulus at dusk: the forecast clearing of the low deck is not to be trusted (3 Nov 2026: 0.74-0.90 forecast for 00-03 UT, overcast all night; on the four
        // evenings of Oct-Nov 2026 with the pattern the deck stayed at least half the night). It lowers a good verdict one step; it does not keep the telescope in.
        const QJsonObject nsc = Weather::northSeaStratocumulus(o.site.latDeg, o.site.lonDeg, originDataDir());
        const bool gloom = nsc["pattern"].toBool();
        QString clearsFrom;                                                            // the first dark hour the forecast has the low cloud gone
        for (const QJsonValue& hv : wx["hours"].toArray()) {
            const QJsonObject h = hv.toObject(); const QDateTime a = parseZ(h["utc"].toString().left(19) + "Z");
            if (a.addSecs(3600) > std::max(darkStart, now) && a < darkEnd && h["low"].toDouble() < 30 && h["quality"].toDouble() >= o.minQuality) { clearsFrom = loc(a); break; }
        }
        const QString verdict = wet ? "KEEP IT IN" : windy ? "TOO WINDY" : risky ? "RAIN RISK" : best >= 90 && !gloom ? "WORTH PUTTING OUT" : best >= 40 ? "MARGINAL" : "POOR FORECAST";
        QString when; for (const Win& w : wins) when += (when.isEmpty() ? "" : ", ") + loc(w.a) + "-" + loc(w.b);
        const QString rainSpan = riskFrom + "-" + riskTo;      // the risky hours include the wet ones
        subject = QString("[Origin] Dusk: %1%2%3%4").arg(verdict, (wet || risky ? QString(" - rain %1 (up to %2%)").arg(rainSpan).arg(maxProb, 0, 'f', 0) : QString())
                                                                   + (windy ? QString(" - gusts to %1 m/s").arg(std::max(gustMax, mw["gust_ms"].toDouble()), 0, 'f', 0) : QString()),
                                                     wins.isEmpty() ? (wet || risky ? QString() : QString(" - no usable hours forecast (but it has been wrong before)")) : " - clear " + when,
                                                     gloom ? " - North Sea stratocumulus, clearing doubtful" : "");
        const QString afterNote = afterRain > 0 ? QString(" The clear spell after it (%1 min) is only worth it if someone puts the telescope out once the rain has passed.").arg(afterRain) : QString();
        body = QString("%1 (night of %2)\n\nVERDICT: %3\n").arg(verdict, title,
                 wet ? "keep the telescope in: rain is forecast " + rainSpan + " (>= 50% chance or >= 0.2 mm in an hour) and parking does not keep it dry." + afterNote
                 : windy ? "keep the telescope in: the gusts are over the limit (see Wind below) and a tripod blown over is a write-off. Parking does not make a gust safe."
                 : risky ? QString("do not leave it out unattended: up to %1% chance of rain %2.").arg(maxProb, 0, 'f', 0).arg(rainSpan) + afterNote
                 : best >= 90 && !gloom ? "put the telescope out." : best >= 90 ? "the forecast is good, but the low cloud now overhead is the kind the models clear too soon (see below); worth trying, expect less than forecast."
                 : best >= 40 ? "only short gaps are forecast; worth trying."
                 : gloom ? "the forecast is poor and the low cloud overhead is the kind that stays all night (see below): only worth putting out if you can see stars."
                 : "the forecast is poor, but forecasts here have often been too pessimistic, so it is not a reason to stay in. Trying costs only the put-out; if it is out and answering, autorun will image whatever breaks.");
        body += QString("Sunset %1, astronomical dark %2 to %3. %4 of the %5 dark minutes are forecast usable; longest clear stretch %6 min.\n").arg(loc(sunset), loc(darkStart), loc(darkEnd)).arg(total).arg(int(darkStart.secsTo(darkEnd) / 60)).arg(best);
        if (wx.contains("rain_from")) body += "Rain is forecast from " + locJ(wx["rain_from"]) + ".\n";
        body += windLine;
        if (const QJsonObject sat = Weather::satelliteCloud(o.site.latDeg, o.site.lonDeg, originDataDir()); sat["ok"].toBool())
            body += QString("Satellite (Meteosat cloud mask, %1): %2% cloud within 5 km, %3% within 15 km, %4% within 30 km.\n").arg(loc(QDateTime::fromString(sat["seen_time"].toString(), Qt::ISODate)))
                        .arg(std::round(sat["cover_5km"].toDouble() * 100)).arg(std::round(sat["cover_15km"].toDouble() * 100)).arg(std::round(sat["cover_30km"].toDouble() * 100));
        if (gloom) body += QString("\nNORTH SEA STRATOCUMULUS: %1. High pressure with a light wind off the North Sea keeps a damp layer under the inversion and feeds it all night; "
                                   "the models tend to clear it too soon (3 Nov: forecast clear 00-03, overcast all night)%2. Showers can fall from it even when the forecast says 0-2%.\n")
                           .arg(nsc["why"].toString(), clearsFrom.isEmpty() ? QString() : ". The forecast has the low cloud gone from " + clearsFrom + ": treat that as doubtful");
        { const QJsonObject acc = forecastAccuracy(); body += "\n" + trackRecordLine(acc) + "\n"; }
        body += "\nUsable windows (local): " + (when.isEmpty() ? "none" : when) + "\n\nHour by hour (local): mean cloud (low/mid/high) of 7 models, rain chance, blended quality (range across models), gust\n";
        for (const QJsonValue& hv : wx["hours"].toArray()) {
            const QJsonObject h = hv.toObject();
            body += QString("  %1  %2% (%3/%4/%5)  rain %6%  %7 (models %8-%9)  gust %11 m/s%12  %10\n").arg(loc(parseZ(h["utc"].toString().left(19) + "Z")), QString::number(h["cloud"].toDouble(), 'f', 0).rightJustified(3), QString::number(h["low"].toDouble(), 'f', 0),
                         QString::number(h["mid"].toDouble(), 'f', 0), QString::number(h["high"].toDouble(), 'f', 0), QString::number(h["precip_prob"].toDouble(), 'f', 0), QString::number(h["quality"].toDouble(), 'f', 2),
                         QString::number(h["q_min"].toDouble(), 'f', 2), QString::number(h["q_max"].toDouble(), 'f', 2), h["quality"].toDouble() >= o.minQuality ? "usable" : "")
                         .arg(h["gust_ms"].toDouble(), 0, 'f', 0).arg(h["gust_ms"].toDouble() > Weather::kGustLimitMs ? " (too windy)" : "");
        }
        if (!S["plan"].toArray().isEmpty()) {
            body += "\nPlan for the usable hours:\n";
            for (const QJsonValue& v : S["plan"].toArray()) {
                const QJsonObject e = v.toObject(); QStringList bs; for (const QJsonValue& bv : e["backups"].toArray()) bs << bv.toObject()["key"].toString();
                body += QString("  %1-%2  %3 (alt %4->%5)%6\n").arg(loc(parseZ(e["start"].toString())), loc(parseZ(e["end"].toString())), e["name"].toString()).arg(e["alt_start"].toInt()).arg(e["alt_end"].toInt())
                            .arg(bs.isEmpty() ? QString() : "   backups: " + bs.join(", "));
            }
        }
    } else {
        const QVector<QPair<QDateTime, double>> nc = Weather::nowcast(o.site.latDeg, o.site.lonDeg, 3);
        const QDateTime horizon = darkEnd.addSecs(3600);
        double maxProb = 0, sumMm = 0, maxGust = 0, minDew = 99, minVis = 1e9, maxHum = 0; QString rainFrom; int n = 0;
        for (const Weather::Hour& h : hrs) {
            if (h.utc.addSecs(3600) < now || h.utc > horizon) continue;
            ++n; maxProb = std::max(maxProb, h.precipProb); sumMm += h.precip; maxGust = std::max(maxGust, h.gust); minDew = std::min(minDew, h.temp - h.dew); minVis = std::min(minVis, h.visibilityM); maxHum = std::max(maxHum, h.humidity);
            if (rainFrom.isEmpty() && (h.precipProb >= 50 || h.precip >= 0.2)) rainFrom = loc(h.utc);
        }
        double ncMm = 0; QString ncFrom; for (const auto& q : nc) { ncMm += q.second; if (ncFrom.isEmpty() && q.second >= 0.1) ncFrom = loc(q.first); }
        const bool unsafe = !rainFrom.isEmpty() || ncMm >= 0.2 || windy, caution = !unsafe && (maxProb >= 25 || minDew < 1.0);
        const QString verdict = unsafe ? "NOT SAFE" : caution ? "CAUTION" : "SAFE";
        int usableAfter = 0; for (const QJsonValue& hv : wx["hours"].toArray()) { const QJsonObject h = hv.toObject(); const QDateTime a = parseZ(h["utc"].toString().left(19) + "Z");
            if (h["quality"].toDouble() >= o.minQuality && a.addSecs(3600) > now) usableAfter += 60; }
        subject = QString("[Origin] %1: %2 to put out%3").arg(nightAt.toTimeZone(zone).toString("HH:mm"), verdict, unsafe ? (windy && rainFrom.isEmpty() && ncMm < 0.2 ? QString(" - gusts to %1 m/s").arg(std::max(gustMax, mw["gust_ms"].toDouble()), 0, 'f', 0) : ncFrom.isEmpty() ? " - rain from " + rainFrom : " - rain within 3 h (" + ncFrom + ")") : caution ? "" : QString(" - dry until %1").arg(loc(darkEnd)));
        body = QString("%1 for leaving the telescope out tonight (%2).\n\n").arg(verdict, title);
        body += unsafe ? (windy ? "VERDICT: keep it in (or take it in now): too windy.\n" : "VERDICT: keep it in (or take it in before the rain).\n") : caution ? "VERDICT: possible, but keep an eye on it.\n" : "VERDICT: safe to put out; no rain forecast before dawn.\n";
        body += QString("\nNext %1 forecast hours (to %2): rain chance up to %3%, %4 mm in total, wind gusts up to %5 m/s (%6 mph), lowest temperature-dew point margin %7 degC, humidity up to %8%, visibility down to %9 km.\n")
                    .arg(n).arg(loc(horizon)).arg(maxProb, 0, 'f', 0).arg(sumMm, 0, 'f', 1).arg(maxGust, 0, 'f', 0).arg(maxGust * 2.237, 0, 'f', 0).arg(minDew, 0, 'f', 1).arg(maxHum, 0, 'f', 0).arg(minVis / 1000, 0, 'f', 0);
        body += windLine;
        if (!rainFrom.isEmpty()) body += "Rain (>= 50% chance or >= 0.2 mm) first forecast at " + rainFrom + ".\n";
        if (!nc.isEmpty()) body += QString("Next 3 hours at 15-minute resolution: %1 mm%2.\n").arg(ncMm, 0, 'f', 1).arg(ncFrom.isEmpty() ? ", dry" : ", first rain at " + ncFrom);
        body += QString("Usable imaging sky still forecast: %1 min.\n").arg(usableAfter);
        if (minDew < 1.0) body += "Dew risk: the air is within 1 degC of the dew point at some point; use the dew heater.\n";
    }
    body += footer;

    QJsonObject out{{"ok", true}, {"kind", kind}, {"night", night}, {"subject", subject}, {"body", body}};
    const QString dir = originDataDir() + "/briefings"; QDir().mkpath(dir);
    QFile cf(dir + "/" + night + "_" + kind + ".txt"); if (cf.open(QIODevice::WriteOnly | QIODevice::Truncate)) { cf.write(("Subject: " + subject + "\n\n" + body).toUtf8()); out["saved"] = cf.fileName(); }
    if (p.v.contains("send") || p.v.contains("auto")) {
        const QJsonObject r = Mail::send(subject, body, str(p, "to"));
        out["sent"] = r["ok"].toBool(); if (!r["ok"].toBool()) out["send_error"] = r["error"];
        if (r["ok"].toBool() && p.v.contains("auto")) { sent[night + "_" + kind] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate); QFile f(originDataDir() + "/briefings_sent.json"); if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(sent).toJson()); }
        out["ok"] = r["ok"].toBool();
    }
    return out;
}

QJsonObject cmdMailTest(const Parsed& p, const Cmd&)
{
    return Mail::send("[Origin] test message", "If you can read this, the OriginHeadless briefing e-mails can reach you.\n" + QDateTime::currentDateTime().toString(Qt::ISODate), str(p, "to"));
}

QJsonObject cmdNow(const Parsed& p, const Cmd& c)
{
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    const QJsonObject S = Planner::schedule(o);
    if (!S["ok"].toBool()) return S;
    const QDateTime now = QDateTime::currentDateTimeUtc(), ds = parseZ(S["dark_start"].toString()), de = parseZ(S["dark_end"].toString());
    const QJsonObject tc = call("target", {}, 5000);
    const QString cur = tc["ok"].toBool() ? tc["target"].toString() : QString();
    QString planned;
    for (const QJsonValue& v : S["plan"].toArray()) { const QJsonObject e = v.toObject(); if (parseZ(e["start"].toString()) <= now && now <= parseZ(e["end"].toString()).addSecs(300)) planned = e["key"].toString(); }
    QJsonArray obs;
    QList<QJsonObject> ts; for (const QJsonValue& v : S["targets"].toArray()) ts.append(v.toObject());
    std::stable_sort(ts.begin(), ts.end(), [](const QJsonObject& a, const QJsonObject& b) { return a["priority"].toInt() > b["priority"].toInt(); });
    for (const QJsonObject& t : ts)
        if (parseZ(t["window_start"].toString()) <= now && now <= parseZ(t["window_end"].toString()))
            obs.append(QJsonObject{{"key", t["key"]}, {"minutes_left", std::round(now.secsTo(parseZ(t["window_end"].toString())) / 60.0)}, {"priority", t["priority"]}, {"peak_utc", t["peak"]},
                                   {"peak_alt", t["peak_alt"]}, {"planned", t["key"].toString() == planned}, {"current", !cur.isEmpty() && t["key"].toString() == cur}});
    QJsonObject r{{"ok", true}, {"now_utc", now.toString("HH:mm")}, {"dark", ds <= now && now <= de}, {"dark_start", S["dark_start"]}, {"dark_end", S["dark_end"]},
                  {"minutes_to_dark", now < ds ? std::round(now.secsTo(ds) / 60.0) : 0}, {"minutes_to_dawn", now < de ? std::round(now.secsTo(de) / 60.0) : 0},
                  {"moon_illumination", S["moon_illumination"]}, {"current_target", cur.isEmpty() ? QJsonValue() : QJsonValue(cur)}, {"observable_now", obs}};
    if (!tc["ok"].toBool()) r["server_note"] = tc["error"];
    if (!g_wx.isEmpty()) r["forecast"] = g_wx;
    const QJsonObject wx = S["weather"].toObject();
    if (!wx.isEmpty()) {
        QVector<Weather::Hour> hrs; QJsonObject w{{"usable_dark_minutes", wx["usable_minutes"]}, {"dark_minutes", wx["dark_minutes"]}};
        if (wx.contains("rain_from")) w["rain_from"] = wx["rain_from"];
        for (const QJsonValue& v : wx["hours"].toArray()) { const QJsonObject h = v.toObject(); const QDateTime t = parseZ(h["utc"].toString().left(19) + "Z"); if (t <= now && now < t.addSecs(3600)) { w["now"] = h; break; } }
        r["weather"] = w;
    }
    return r;
}

bool waitIdle(int timeoutS)
{
    QElapsedTimer t; t.start(); QString seen;
    while (t.elapsed() < timeoutS * 1000) {
        const QString st = call("status", {}, 10000)["last"].toObject()["TaskController/GetStatus"].toObject()["State"].toString();
        if (!st.isEmpty()) seen = st;
        if (seen.toUpper() == "IDLE" && t.elapsed() > 5000) return true;
        sleepMs(3000);
    }
    note({{"warning", "TaskController did not report IDLE"}, {"last_state", seen}});
    return false;
}

// The "not before" guard for slewing. "dusk" (the default) means the Sun is below --slew-sun-alt (-12 deg, nautical twilight) at the site, which follows the
// seasons; HH:MM keeps a fixed local clock time for the evening. Returns the reason when it is too early, else an empty string.
QString tooEarlyToSlew(const QString& spec, const Astro::Site& site)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (spec.contains(':')) {
        const QStringList hm = spec.split(':'); const QDateTime loc = QDateTime::currentDateTime(), nb(loc.date(), QTime(hm.value(0).toInt(), hm.value(1).toInt()));
        return (loc < nb && loc.time().hour() >= 6) ? QString("before %1 local").arg(spec) : QString();
    }
    const double alt = Astro::altAz(Astro::sunPosition(now), site, now).alt;
    return alt > -12.0 ? QString("the Sun is at %1 deg (slewing waits for -12 deg)").arg(alt, 0, 'f', 1) : QString();
}

QJsonObject cmdGo(const Parsed& p, const Cmd& c)
{
    { const QString early = tooEarlyToSlew(str(p, "not-before", "dusk"), Astro::Site{num(p, c, "lat"), num(p, c, "lon")}); if (!early.isEmpty()) return failure("too early: " + early + "; refusing to slew"); }
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    o.weather.clear();                              // the forecast guides planning; at the telescope the sky monitor decides
    const QJsonObject t = Planner::findTarget(o, str(p, "name"));
    if (!t["ok"].toBool()) return t;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (!(parseZ(t["window_start"].toString()) <= now && now <= parseZ(t["window_end"].toString())))
        return failure(QString("%1 is outside its observable window (%2 to %3); refusing to slew").arg(t["key"].toString(), t["window_start"].toString(), t["window_end"].toString()));
    QJsonObject before = call("mount_status", {}, 15000);
    if (!before["ok"].toBool()) return before;
    note({{"step", "pointing before"}, {"mount", before["mount"]}});
    note({{"step", "going to"}, {"target", t["name"]}, {"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}});
    QJsonObject r;
    if (!(r = call("monitor", {{"lat_deg", o.site.latDeg}, {"lon_deg", o.site.lonDeg}, {"auto_stack", true}}))["ok"].toBool()) return r;
    if (!(r = call("target", {{"name", t["key"]}, {"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}}))["ok"].toBool()) return r;
    if (!(r = call("goto", {{"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}}, 240000))["ok"].toBool()) return r;
    const bool idle = waitIdle(180);
    r = call("set", {{"exposure", num(p, c, "exposure")}, {"iso", int(num(p, c, "iso"))}});        // the telescope reverts these after a slew
    return {{"ok", r["ok"].toBool()}, {"target", t["key"]}, {"idle_after_slew", idle}, {"exposure", num(p, c, "exposure")}, {"iso", int(num(p, c, "iso"))}};
}

QJsonObject cmdPark()
{
    const QJsonObject st = call("stack", {}, 60000);
    const QJsonObject r = call("goto", {{"ra_hours", 2.5303}, {"dec_deg", 89.264}}, 240000);   // Polaris
    return {{"ok", r["ok"].toBool()}, {"parked_at", "Polaris"}, {"stack", st}, {"goto", r}};
}

QJsonObject cmdFocusSweep(const Parsed& p, const Cmd& c)
{
    const int span = int(num(p, c, "span")), step = std::max(1, int(num(p, c, "step"))), frames = int(num(p, c, "frames"));
    const QString dir = p.v.contains("dir") ? str(p, "dir") : QDir::tempPath() + "/originctl_sweep";
    QDir().mkpath(dir);
    const QJsonObject st = call("focuser_status", {}, 15000);
    if (!st["ok"].toBool()) return st;
    const int start = st["focuser"].toObject()["Position"].toInt();
    QJsonArray results; QJsonObject best; double bestHfr = 1e9; bool good = false;
    for (int pos = start - span; pos <= start + span; pos += step) {
        const QJsonObject mv = call("focuser_move", {{"position", pos}, {"max_step", span + step + 100}}, 90000);
        if (!mv["ok"].toBool()) { results.append(QJsonObject{{"position", pos}, {"error", mv["error"]}}); break; }
        QList<double> h; int stars = 0;
        for (int f = 0; f < frames; ++f) {
            // explicit exposure: the snapshot then re-sends the capture parameters, otherwise the frame after a focuser move comes back as a PNG
            const QJsonObject sn = call("snapshot", {{"dir", dir}, {"exposure", num(p, c, "exposure")}, {"iso", 800}, {"binning", 1}}, 60000);
            if (!sn["ok"].toBool()) continue;
            QFile file(sn["path"].toString());
            if (!file.open(QIODevice::ReadOnly)) continue;
            const FocusResult fr = evaluateFocus(file.readAll());
            if (fr.valid && fr.stars >= 5) { h.append(fr.hfrPx); stars += fr.stars; }
        }
        QJsonObject e{{"position", pos}};
        if (!h.isEmpty()) {
            std::sort(h.begin(), h.end()); const double med = h[h.size() / 2];
            e["hfr_px"] = std::round(med * 1000) / 1000; e["stars"] = stars / int(h.size()); e["frames"] = int(h.size());
            good = true; if (med < bestHfr) { bestHfr = med; best = e; }
        } else { e["hfr_px"] = QJsonValue(); e["note"] = "too few measurable stars (badly defocused, or the telescope returned a non-FITS frame)"; }
        results.append(e); note(e);
    }
    const int final = p.v.contains("apply") && good ? best["position"].toInt() : start;
    const QJsonObject back = call("focuser_move", {{"position", final}, {"max_step", 2 * span + step + 200}}, 90000);          // the sweep ends at the far edge: the way back is up to 2 spans
    return {{"ok", good}, {"unit", "HFR in full-resolution sensor pixels, lower is better"}, {"start", start}, {"best", best}, {"applied", p.v.contains("apply") && good}, {"final", back}, {"results", results}};
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// run: the unattended supervisor. Follows the night plan block by block; reacts to what the server reports:
//   obstruction (tree line, building)  -> leave at once for a backup target, waiting would not help
//   cloud                               -> keep probing for --cloud-patience minutes, then go to a backup target far away in the sky, else keep waiting;
//                                          after --give-up minutes of cloud on one block, move on to the next block
//   focus drift                         -> narrow focus sweep (at most every 20 min), apply the best position, resume
//   rain forecast within the hour       -> stop, park, end the night
//   telescope not initialised           -> before every block: raise a low tube over the trees, initialize, check IsReady; no stars: retry every 5 min while the block lasts
//   goto fails                          -> check the link and the initialisation, try once more; still failing: a backup target for the rest of the block, else skip the block
//   sequence will not start or restart  -> cancel the capture twice and retry; still stuck: reboot the telescope (twice a night), initialize, go back to the target
//   sequence keeps stopping             -> wait for the server's own reconnect (else connect; 13 min at most), restart the sequence; a 7th stop in one block skips it
//   daemon stops answering              -> restart it (twice a night), reconnect, re-initialise if needed, go back to the target
//   camera stuck in a capture           -> cancel twice; still stuck: reboot the telescope, wait for the link, initialize, go back to the target, resume (twice a night)
//   aux bus down (mount or focuser not answering, -802/-809, for 90 s) -> stop capturing (the frames are not cloud), e-mail, reboot once; still down: e-mail for a power cycle and wait
//                                          for it until dawn, then initialize and go back to the target
//   a request from OriginWatch's Tasks tab -> see "run control" below (override the target, end the override, replan, stop)
// A block that cannot be observed is skipped and the night goes on; the run ends early only for rain, a stop, a fault a reboot did not clear, a telescope gone from the network,
// or the same trouble three blocks running. Then it hands straight back to autorun, which relaunches unless the same failure ended the last two runs.
// Every decision is logged to stderr and to <data dir>/run_<date>.jsonl, the run's end with its reason ("run_end"). The night ends parked on Polaris.
// ---------------------------------------------------------------------------------------------------------------------------------------
struct RunState {
    Planner::Options o; QTimeZone zone; QDateTime darkEnd;
    double maxExposure = 20, ceiling = 20; int iso = 800; double patienceMin = 10, giveUpMin = 60; QString host;   // ceiling: this block's longest exposure before field rotation (the sequencer's auto exposure works under it)
    bool isoFallbackDone = false, rain = false;
    QDateTime lastRefocus, lastForecast; QStringList tried;
    int switches = 0, refocuses = 0, restarts = 0, blocksDone = 0, reboots = 0;
    int inits = 0, raises = 0, skips = 0, skipStreak = 0, daemonRestarts = 0;    // recoveries tonight: initializes, tube raises, blocks skipped (and how many in a row, for the same reason)
    QString lastSkip, failReason;                           // why the last block was skipped; why the run ended, when it failed (for the log, the e-mail and autorun)
    QString logPath; QJsonArray decisions;
    Parsed args; const Cmd* cmd = nullptr;                  // the run's own options, to plan again after a schedule change
    QString night; QJsonArray plan; int block = -1;         // tonight's plan and the block being run (for run_state.json)
    QJsonObject current;                                    // what is being observed now: {key, until, override}
    qint64 controlDone = 0; bool replan = false, stop = false;
    bool mail = false, trailAlerted = false; int auxReboots = 0;               // --mail (alerts as well as the summary); reboots tried tonight for a dead aux bus
    QDateTime lastDewCheck; bool dewAlerted = false, dewRisk = false;       // dewWatch()
    double skyRefMin = 0;                                   // --sky-ref
    double skyRefSize = 50;                                 // --sky-ref-size
    double glowRefMin = 60;                                 // --glow-ref
    bool rainWatch = true; double rainMm = 1, rainRate = 1, rainHeavyMin = 10, rainWarnMin = 45, rainStowMin = 10;   // --rain-*
    QDateTime lastRadar, rainWarnedAt, rainDryAt; QJsonObject radar;           // rainCheck(); rainDryAt: when the last rain event cleared
};
RunState g_run;

void runLog(const QString& what, QJsonObject extra = {})
{
    extra["time"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate); extra["decision"] = what;
    note(extra); g_run.decisions.append(extra);
    QFile f(g_run.logPath);
    if (f.open(QIODevice::Append)) f.write(QJsonDocument(extra).toJson(QJsonDocument::Compact) + "\n");
}

// ---- run control. OriginWatch (Tasks tab) writes <data dir>/run_control.json: {"id": N, "action": ..., ...}; each id is acted on once, on the supervisor's 20 s tick:
//   override {name | ra_hours+dec_deg, minutes}  stop the current block, observe that target for `minutes` (to its setting or dawn at most; cloud does not send it to a backup),
//                                                then resume the interrupted block if it has time left
//   end_override                                 end an override early and resume the plan
//   replan                                       plan the rest of the night again (after the boosts or tonight's skip list changed)
//   stop {park}                                  end the run (and park, the default)
// The supervisor reports in <data dir>/run_state.json: pid, night, updated, current target, the plan with the block being run, the last request id handled.
struct Control { qint64 id = 0; QString action; QJsonObject req; };
QString controlPath() { return originDataDir() + "/run_control.json"; }
QJsonObject readJsonFile(const QString& path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject(); }

// Extras (~/.config/origin/extras.json): sessions slotted into a night by hand, e.g. an asteroid track; see cmdExtras. The run calls this between blocks
// and every poll inside a block: when one is due it runs it (the caller has stopped the sequence) and returns true.
QJsonObject dueExtra(const QDateTime& now);
bool runExtra(const QJsonObject& e);
// Flats remembered for dawn ('flats --next-dawn', ~/.config/origin/flats_request.json): the run takes them before it parks; see dawnFlats.
QJsonObject dawnFlats();

void writeRunState(const QString& phase = "running")
{
    QJsonObject st{{"pid", double(QCoreApplication::applicationPid())}, {"night", g_run.night}, {"phase", phase}, {"updated", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
                   {"current", g_run.current}, {"block", g_run.block}, {"plan", g_run.plan}, {"control_done", double(g_run.controlDone)}, {"log", g_run.logPath}};
    QSaveFile f(originDataDir() + "/run_state.json");
    if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(st).toJson()); f.commit(); }
}

bool takeControl(Control* out)
{
    const QJsonObject j = readJsonFile(controlPath());
    const qint64 id = qint64(j["id"].toDouble());
    if (id <= g_run.controlDone) return false;
    g_run.controlDone = id; out->id = id; out->action = j["action"].toString(); out->req = j;
    runLog("control", {{"id", double(id)}, {"action", out->action}, {"request", j}});
    writeRunState();
    return true;
}

// the target of an override request, or {ok:false, error}
QJsonObject overrideTarget(const QJsonObject& req)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QJsonObject t; QDateTime until = now.addSecs(qint64(std::clamp(req["minutes"].toDouble(60), 5.0, 600.0) * 60));
    if (req.contains("ra_hours") && req.contains("dec_deg")) {
        const double ra = req["ra_hours"].toDouble(), dec = req["dec_deg"].toDouble();
        const Astro::AltAz aa = Astro::altAz({ra, dec}, g_run.o.site, now);
        if (aa.alt < 10) return failure(QString("RA %1 h Dec %2 deg is at altitude %3 deg now; refusing").arg(ra, 0, 'f', 3).arg(dec, 0, 'f', 2).arg(aa.alt, 0, 'f', 0));
        t = {{"ok", true}, {"key", req["name"].toString(QString("RA%1_Dec%2").arg(ra, 0, 'f', 2).arg(dec, 0, 'f', 1))}, {"ra_hours", ra}, {"dec_deg", dec}};
    } else {
        Planner::Options o = g_run.o; o.weather.clear();
        t = Planner::findTarget(o, req["name"].toString());
        if (!t["ok"].toBool()) return failure("not observable tonight: " + req["name"].toString());
        const QDateTime w1 = parseZ(t["window_end"].toString());
        if (!(parseZ(t["window_start"].toString()) <= now && now < w1)) return failure(QString("%1 is outside its observable window now").arg(t["key"].toString()));
        until = std::min(until, w1);
    }
    until = std::min(until, g_run.darkEnd);
    t["override_until"] = until.toString(Qt::ISODate);
    return t;
}

// Rain stops nothing unless --stop-for-rain: the telescope has no dome, so parking does not keep it dry, and the dew heater copes with light rain (the user, 3 Nov 2026).
// Without the flag rain is handled as cloud: the frames show it, and the cloud handling waits, moves on or picks a backup.
bool g_stopForRain = false;
bool rainSoon(int aheadMin = 60)
{
    if (!g_stopForRain) return false;
    QVector<Weather::Hour> hrs;
    if (!Weather::fetch(g_run.o.site.latDeg, g_run.o.site.lonDeg, 2, 20, originDataDir(), &hrs)["ok"].toBool()) return false;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (const Weather::Hour& h : hrs)
        if (h.utc >= now.addSecs(-1800) && h.utc <= now.addSecs(aheadMin * 60) && (h.precipProb >= 60 || h.precip >= 0.2)) return true;
    return false;
}

// The rain radar (--rain-watch), at most every 5 minutes: the latest Weather::radarRain, and whether its rain is worth acting on (over --rain-mm in the next
// 2 hours, or --rain-heavy minutes over --rain-rate: under that the dew heater dries the corrector, about 0.35 mm/h at full power). Mails one warning per rain
// event when it is due within --rain-warn minutes; a new event needs an hour without one. Parking would not help (it leaves the corrector facing the rain):
// the warning is so the rig can be covered or brought in.
void mailAlert(const QString& subject, const QString& body);
struct RainCall { bool ok = false, act = false; int eta = -1; QJsonObject r; };
RainCall rainCheck(bool force = false)
{
    RainCall c;
    if (!g_run.rainWatch) return c;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (force || !g_run.lastRadar.isValid() || g_run.lastRadar.secsTo(now) >= 300) {
        g_run.lastRadar = now;
        const QJsonObject r = Weather::radarRain(g_run.o.site.latDeg, g_run.o.site.lonDeg, 120, g_run.rainRate);
        if (r["ok"].toBool() || !g_run.radar["ok"].toBool()) g_run.radar = r;        // a failed fetch keeps the last good reading (it ages out below)
        if (r["ok"].toBool() && r["eta_min"].toInt() >= 0) runLog("radar", r);
        if (!r["ok"].toBool()) runLog("radar_unavailable", {{"error", r["error"]}});
    }
    c.r = g_run.radar;
    const QDateTime ft = QDateTime::fromString(c.r["frame_time"].toString(), Qt::ISODate);
    c.ok = c.r["ok"].toBool() && ft.isValid() && ft.secsTo(now) < 40 * 60;
    if (!c.ok) return c;
    // the reading is for the frame's time: minutes from now
    c.eta = c.r["eta_min"].toInt() < 0 ? -1 : std::max(0, int(c.r["eta_min"].toInt() - ft.secsTo(now) / 60));
    c.act = c.eta >= 0 && (c.r["total_mm"].toDouble() >= g_run.rainMm || c.r["heavy_min"].toDouble() >= g_run.rainHeavyMin);
    if (!c.act) { if (g_run.rainWarnedAt.isValid() && !g_run.rainDryAt.isValid()) g_run.rainDryAt = now; return c; }
    g_run.rainDryAt = QDateTime();
    const bool newEvent = !g_run.rainWarnedAt.isValid() || (g_run.rainDryAt.isValid() && g_run.rainDryAt.secsTo(now) >= 3600);
    if (c.eta <= g_run.rainWarnMin && (newEvent || !g_run.rainWarnedAt.isValid())) {
        g_run.rainWarnedAt = now;
        const QDateTime at = now.addSecs(c.eta * 60);
        runLog("rain_warning", {{"eta_min", c.eta}, {"radar", c.r}});
        if (g_run.mail)
            mailAlert(QString("rain due about %1 UTC").arg(at.toString("HH:mm")),
                      QString("The rain radar (frame %1 UTC) has rain heading for the site at %2 km/h, arriving in about %3 minutes (%4 UTC): about %5 mm over the next 2 hours, "
                              "peaking at %6 mm/h, %7 minutes over %8 mm/h.\n\nParking would not keep it dry. Cover the telescope or bring it in. "
                              "%9 minutes before the rain the run stops imaging and points the tube straight up with tracking off (the corrector is sealed; the fans and vents face the ground), "
                              "and carries on once it has been dry for 10 minutes.")
                          .arg(ft.toString("HH:mm")).arg(c.r["speed_kmh"].toDouble(), 0, 'f', 0).arg(c.eta).arg(at.toString("HH:mm")).arg(c.r["total_mm"].toDouble(), 0, 'f', 1)
                          .arg(c.r["peak_mmh"].toDouble(), 0, 'f', 1).arg(c.r["heavy_min"].toDouble(), 0, 'f', 0).arg(g_run.rainRate, 0, 'f', 1).arg(g_run.rainStowMin, 0, 'f', 0));
    }
    return c;
}

// The exposure for a block: --max-exposure is the ceiling for the faintest targets, scaled down to 40% of it for bright ones (faintness 0, e.g. M1, M27, M45: 8 s of a 20 s ceiling) because
// a bright target needs less time per frame to stand out of the sky and keeps its stars and core from saturating; both are then limited by field rotation. No faintness in the entry (a backup target
// from an older plan) means the full ceiling.
double exposureFor(const QJsonObject& t, const QDateTime& from, const QDateTime& to)
{
    double lim = g_run.maxExposure * (0.4 + 0.6 * std::clamp(t["faintness"].isDouble() ? t["faintness"].toDouble() : 1.0, 0.0, 1.0));
    const QDateTime mid = from.addSecs(from.secsTo(to) / 2);
    for (const QDateTime& when : {from, mid, to}) {
        const Planner::RotLimit r = Planner::maxExposure(t["ra_hours"].toDouble(), t["dec_deg"].toDouble(), g_run.o.site, when, 2.0);
        if (std::isfinite(r.tMax)) lim = std::min(lim, r.tMax);
    }
    return std::max(1.0, std::floor(lim));
}

QJsonObject slewTo(const QJsonObject& t, double exposure, int iso)
{
    QJsonObject r;
    if (!(r = call("monitor", {{"lat_deg", g_run.o.site.latDeg}, {"lon_deg", g_run.o.site.lonDeg}, {"auto_stack", true}}))["ok"].toBool()) return r;
    if (!(r = call("target", {{"name", t["key"]}, {"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}}))["ok"].toBool()) return r;     // resumes a saved stack of that name
    if (!(r = call("goto", {{"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}}, 240000))["ok"].toBool()) return r;
    waitIdle(180);
    return call("set", {{"exposure", 0.5}, {"iso", iso}});
}

bool startSeq(double exposure, int iso, const QDateTime& endUtc, bool focusPause)
{
    // the daemon may have been restarted under us and come back stacking into "auto" (2026-10-30): put the block's target back before capturing
    const QString key = g_run.current["key"].toString();
    if (!key.isEmpty() && g_run.current.contains("ra_hours") && call("target", {}, 5000)["target"].toString() != key) {
        call("monitor", {{"lat_deg", g_run.o.site.latDeg}, {"lon_deg", g_run.o.site.lonDeg}, {"auto_stack", true}});
        const QJsonObject tr = call("target", {{"name", key}, {"ra_hours", g_run.current["ra_hours"]}, {"dec_deg", g_run.current["dec_deg"]}});
        runLog("target_restored", {{"target", key}, {"resumed", tr["resumed"]}});
    }
    const QJsonObject r = call("sequence", {{"action", "start"}, {"exposure", exposure}, {"iso", iso}, {"pipeline", true}, {"focus_pause", focusPause},
                                            {"auto_exposure", true}, {"min_exposure", 1.0}, {"max_exposure", std::max(g_run.ceiling, exposure)}, {"lat_deg", g_run.o.site.latDeg},
                                            {"until_local", endUtc.toTimeZone(g_run.zone).toString("HH:mm")}});
    return r["ok"].toBool() && r["status"].toObject()["active"].toBool();
}

// the link to the telescope is up again (the server reconnects by itself after a drop); falls back to asking it to connect after `nudgeS`
bool waitLink(int timeoutS, int nudgeS)
{
    QElapsedTimer t; t.start(); bool nudged = false;
    while (t.elapsed() < timeoutS * 1000LL) {
        if (call("status", {{"fresh", true}}, 20000)["connected"].toBool()) return true;
        if (!nudged && t.elapsed() > nudgeS * 1000LL && !g_run.host.isEmpty()) { nudged = true; call("connect", {{"host", g_run.host}}, 60000); continue; }
        sleepMs(5000);
    }
    return false;
}

// A camera that stays in SAMPLE_CAPTURE after two cancels (2026-10-28 00:53) ignores every capture until the telescope restarts; the official app has no recovery for it.
// Reboot (System) clears it, also mid-exposure (tested 2026-10-28 12:57 idle, 13:01 during a 60 s exposure: link back in 25-45 s, camera IDLE, captures fine) but leaves the mount unaligned.
// So: reboot, wait for the link, wait for the camera to report IDLE, initialize (it aligns on stars from wherever the tube points, so cloud can fail it), check alignment.
// Returns "" on success, else why it failed. The caller goes back to the target. At most two per night: a camera that keeps hanging needs a person.
QString ensureInitialised(const QString& context);
QString rebootRecover(const QJsonObject& t)
{
    if (g_run.reboots >= 2) return "already rebooted twice tonight";
    ++g_run.reboots;
    const QJsonObject rb = call("reboot", {{"reason", "camera stuck in a capture"}}, 30000);
    runLog("telescope_reboot", {{"target", t["key"]}, {"ok", rb["ok"]}, {"error", rb["error"]}, {"count", g_run.reboots}});
    if (!rb["ok"].toBool()) return "reboot refused: " + rb["error"].toString();
    sleepMs(15000);                                                              // the link drops at once; the telescope leaves the network for ~15-25 s
    if (!waitLink(300, 120)) return "the telescope did not come back within 5 minutes of the reboot";
    QString tc;
    for (int i = 0; i < 24; ++i) {                                               // up to 2 minutes for a fresh TaskController status
        tc = call("status", {{"fresh", true}}, 20000)["last"].toObject()["TaskController/GetStatus"].toObject()["State"].toString();
        if (tc == "IDLE") break;
        sleepMs(5000);
    }
    runLog("reboot_link_up", {{"target", t["key"]}, {"task_controller", tc}});
    if (tc == "SAMPLE_CAPTURE") return "the camera is still in a capture after the reboot";
    const QString bad = ensureInitialised("after the reboot");
    return bad.isEmpty() ? QString() : "initialize after the reboot: " + bad;
}

// The telescope's internal aux bus can die with the link and the camera still up (4 Nov 2026 00:50: Mount, Focuser and Environment answered -809 "Timed out before response
// from aux device" for 4 h 40 min). The frames then look like cloud and every goto and initialize fails, so the run used to probe "cloud" and skip blocks. Two System Reboots
// came back with -28 "Failed to initialize LED ring due to Unknown aux bus error code"; only a power cycle at the telescope cleared it.
// The daemon reports the devices that stopped answering in status "aux_lost" {device: seconds}; the run acts when the mount or the focuser has been down 90 s.
double auxDownS(QJsonObject* devices = nullptr)
{
    const QJsonObject aux = call("status", {{"fresh", true}}, 20000)["aux_lost"].toObject();
    if (devices) *devices = aux;
    return std::max(aux["Mount"].toDouble(0), aux["Focuser"].toDouble(0));
}

void mailAlert(const QString& subject, const QString& body)
{
    if (!g_run.mail) return;
    const QJsonObject r = Mail::send("[Origin] " + subject, body + "\n\nRun log: " + g_run.logPath + "\n");
    note({{"alert_mail", r["ok"]}, {"subject", subject}, {"error", r["error"]}});
}

// Recover from a dead aux bus: one reboot a night (it costs the alignment, and on 4 Nov it did not help), then wait for someone to power-cycle the telescope, until `until`.
// Returns "" when the mount answers again (the caller initializes and goes back to the target), else why not. A stop request ends the wait (g_run.stop).
QString auxRecover(const QJsonObject& t, const QDateTime& until)
{
    QJsonObject dev; const double down = auxDownS(&dev);
    runLog("aux_lost", {{"target", t["key"]}, {"devices", dev}, {"down_s", down}});
    auto restored = [&]() { return call("status", {{"fresh", true}}, 20000)["connected"].toBool() && auxDownS() <= 0
                                   && call("mount_status", {}, 15000)["mount"].toObject()["ErrorCode"].toInt(-1) == 0; };
    if (g_run.auxReboots < 1 && g_run.reboots < 2) {
        ++g_run.auxReboots; ++g_run.reboots;
        mailAlert("aux bus down: rebooting", QString("The telescope's mount%1 stopped answering over its internal aux bus %2 min ago (link and camera still up). Rebooting it once.")
                                                   .arg(dev.contains("Focuser") ? " and focuser" : "").arg(int(down / 60)));
        const QJsonObject rb = call("reboot", {{"reason", "aux bus down"}}, 30000);
        runLog("telescope_reboot", {{"target", t["key"]}, {"ok", rb["ok"]}, {"error", rb["error"]}, {"count", g_run.reboots}, {"why", "aux bus down"}});
        if (rb["ok"].toBool()) {
            sleepMs(15000);
            const bool up = waitLink(300, 120);
            sleepMs(60000);                                                      // long enough for the devices to answer, or for -809 to come back
            const bool ok = up && restored();
            runLog("aux_after_reboot", {{"target", t["key"]}, {"link", up}, {"restored", ok}});
            if (ok) return QString();
        }
    }
    mailAlert("aux bus down: power-cycle the telescope", QString("The mount still does not answer over the telescope's aux bus (a reboot %1). It cannot track, park or initialize until the telescope is "
                                                                 "switched off and on at its power button. The run waits for that until %2 and then carries on by itself.")
                                                             .arg(g_run.auxReboots ? "did not clear it" : "was not possible").arg(until.toTimeZone(g_run.zone).toString("HH:mm")));
    g_run.current = QJsonObject{{"waiting", "aux bus down: power-cycle the telescope"}}; writeRunState("waiting");
    while (QDateTime::currentDateTimeUtc() < until) {
        for (int s = 0; s < 4; ++s) { sleepMs(15000); Control k; if (takeControl(&k) && k.action == "stop") { g_run.stop = true; return "stopped"; } }
        if (restored()) { sleepMs(30000); if (restored()) { runLog("aux_restored", {{"target", t["key"]}}); return QString(); } }   // twice: a telescope just switched on answers before its aux devices do
    }
    return "the mount did not answer again before dawn";
}

// Skipped: this block could not be observed (see g_run.lastSkip), but the night goes on with the next one. Failed: something that needs a person; the run ends.
enum class RunResult { Done, Failed, Rain, Stopped, Skipped };

// The run's own repair of an uninitialised telescope (it starts every evening uninitialised; a reboot or a firmware hiccup also loses it): raise a low tube over the trees,
// initialize, check IsReady. Returns "" when the telescope is ready for gotos, else why not. A failure for want of stars is weather: the caller waits and tries again later.
QString ensureInitialised(const QString& context)
{
    if (initialised()) return QString();
    if (g_run.inits >= 12) return "12 initializes tonight have not left the telescope ready";
    for (int k = 0; k < 2; ++k) {
        if (g_run.raises < 6) {
            const QJsonObject u = raiseTubeIfLow();
            if (u["raised"].toBool() || !u["ok"].toBool()) { ++g_run.raises; runLog("tube_raise", {{"context", context}, {"ok", u["ok"]}, {"from_deg", u["start_tilt_deg"]}, {"to_deg", u["tilt_alt_deg"]}, {"error", u["error"]}}); }
        }
        ++g_run.inits;
        const QJsonObject r = call("initialize", {{"lat_deg", g_run.o.site.latDeg}, {"lon_deg", g_run.o.site.lonDeg}, {"timezone", g_run.o.timeZone}, {"wait", true}, {"timeout", 300}}, 360000);
        const bool ready = waitInitialised();
        runLog("initialize", {{"context", context}, {"ok", r["ok"]}, {"outcome", r["outcome"]}, {"summary", r["summary"]}, {"error", r["error"]}, {"ready", ready}, {"attempt", k + 1}});
        if (ready) return QString();
        if (starFailure(r)) { raiseTubeIfLow(); return "no stars for the alignment: " + r["summary"].toString() + r["error"].toString(); }
    }
    return "initialize did not leave the telescope ready";
}

// Wait, up to the end of the block, for the telescope to become ready (an alignment needs stars: cloud passes). Rain, a stop or a replan end the wait.
QString waitForReady(const QJsonObject& t, const QDateTime& endUtc)
{
    QString bad = ensureInitialised(t["key"].toString());
    while (!bad.isEmpty() && bad.startsWith("no stars") && QDateTime::currentDateTimeUtc().addSecs(600) < endUtc && !g_run.stop && !g_run.replan) {
        runLog("waiting_for_stars", {{"target", t["key"]}, {"why", bad}, {"retry_in_min", 5}});
        g_run.current = QJsonObject{{"waiting", "initialize: " + bad}}; writeRunState("waiting");
        for (int s = 0; s < 10; ++s) { sleepMs(30000); Control k; if (takeControl(&k)) { if (k.action == "stop") { g_run.stop = true; return "stopped"; } if (k.action == "replan") { g_run.replan = true; return "replanning"; } } }
        if (rainSoon()) { g_run.rain = true; return "rain forecast"; }
        bad = ensureInitialised(t["key"].toString());
    }
    return bad;
}

// The block's target cannot be observed: try a backup far from it in the sky for the rest of the block (at most 3 deep), else skip the block. `why` goes to the log and the e-mail.
RunResult runTarget(const QJsonObject& t, const QDateTime& endUtc, int depth, bool isOverride = false);
RunResult backupOrSkip(const QJsonObject& t, const QDateTime& endUtc, int depth, const QString& why)
{
    g_run.tried.append(t["key"].toString());
    if (depth < 3 && initialised()) {
        const QJsonObject bk = Planner::backupTargets(g_run.o, t["ra_hours"].toDouble(), t["dec_deg"].toDouble(), QDateTime::currentDateTimeUtc(), 20, 3, 30, g_run.tried);
        const QJsonArray list = bk["backups"].toArray();
        if (!list.isEmpty()) {
            const QJsonObject next = list.first().toObject();
            runLog("switch", {{"from", t["key"]}, {"to", next["key"]}, {"reason", why}, {"separation_deg", next["separation_deg"]}}); ++g_run.switches;
            return runTarget(next, endUtc, depth + 1, false);
        }
    }
    g_run.lastSkip = why; runLog("block_skipped", {{"target", t["key"]}, {"why", why}});
    return RunResult::Skipped;
}

// Sky reference (--sky-ref): a nebula wider than the field (IC 1396, the Heart and Soul) leaves no sky in its own frames, so its level and colour cannot be told
// from the sky's. Frames of blank sky beside it, at the same altitude (the same airmass and light-pollution level) and the block's exposure and ISO, give the
// stacker the sky to subtract (tools/restack.py): the black level and the sky glow cancel. Azimuth offsets either side, wide enough to put the field SEP deg
// from the target's centre on the sky (an azimuth step shrinks by cos(alt) there); none above 86 deg, where that step passes 60 deg. Auto-stacking is off
// and the live target is "sky_ref" meanwhile, so no stack takes them; each frame is listed in <data dir>/sky_refs.jsonl. The caller has stopped the
// sequence and goes back to the target after.
QJsonObject skyRefHop(const QJsonObject& t, double exposure, int iso)
{
    const QJsonObject m = call("mount_status", {}, 15000)["mount"].toObject();
    const double alt = m["Alt"].toDouble() * 180 / M_PI, az = m["Azm"].toDouble() * 180 / M_PI;
    const double sep = t["size_arcmin"].toDouble() / 120.0 + 1.3;          // the target's radius, the field's half-diagonal (0.77 deg) and a margin
    if (m.isEmpty() || alt > 86 || alt < 15) return {{"ok", false}, {"error", QString("altitude %1 deg").arg(alt, 0, 'f', 1)}};
    const double daz = std::min(60.0, sep / std::cos(alt * M_PI / 180));
    call("monitor", {{"auto_stack", false}}); call("target", {{"name", "sky_ref"}});
    QJsonArray frames; QString err;
    for (const int side : {-1, 1}) {
        const QJsonObject g = call("goto_altaz", {{"alt_deg", alt}, {"az_deg", az + side * daz}, {"wait", true}, {"timeout", 120}}, 150000);
        if (!g["ok"].toBool()) { err = "goto_altaz: " + g["error"].toString(); continue; }
        for (int k = 0; k < 2; ++k) {
            const QJsonObject f = call("snapshot", {{"exposure", exposure}, {"iso", iso}, {"timeout", int(exposure) + 40}}, (int(exposure) + 60) * 1000);
            if (!f["ok"].toBool() || !f["path"].toString().endsWith(".fits", Qt::CaseInsensitive)) { err = "snapshot: " + f["error"].toString(); continue; }
            const QJsonObject rec{{"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"target", t["key"]}, {"file", f["path"].toString()},       // the full path: DATA/frames/sky_ref/ since 2026-11-23
                                  {"exposure", exposure}, {"iso", iso}, {"alt_deg", alt}, {"az_deg", az + side * daz}, {"side", side}, {"separation_deg", sep}};
            frames.append(rec);
            QFile out(originDataDir() + "/sky_refs.jsonl");
            if (out.open(QIODevice::Append)) out.write(QJsonDocument(rec).toJson(QJsonDocument::Compact) + "\n");
        }
    }
    return {{"ok", !frames.isEmpty()}, {"frames", frames.size()}, {"alt_deg", alt}, {"daz_deg", daz}, {"separation_deg", sep}, {"error", err}};
}

// Glow hop (--glow-ref): a target beside a bright star (the Horsehead by Alnitak) reads far above the one dark baseline with no Moon at all, so once the Moon is up
// every frame of it would be moon_glow. Until the target has a moonless history of its own (SkyMonitor's target_dark), one frame of blank sky 2 deg away in each
// of four directions (east and west at the same altitude, 2 deg up and down: the altitude gradient cancels in the pair) measures the sky as it is now without
// the target's glare; the daemon takes their median (one may land on something bright) and judges moon glow against glare + dark baseline. Not stacked: the
// live target is "sky_ref" meanwhile. The caller has stopped the sequence, and goes back to the target and calls glow_reference with the files after.
QJsonObject glowHop(const QJsonObject& t, double exposure, int iso)
{
    const QJsonObject m = call("mount_status", {}, 15000)["mount"].toObject();
    const double alt = m["Alt"].toDouble() * 180 / M_PI, az = m["Azm"].toDouble() * 180 / M_PI;
    if (m.isEmpty() || alt > 84 || alt < 17) return {{"ok", false}, {"error", QString("altitude %1 deg").arg(alt, 0, 'f', 1)}};
    const double sep = std::max(2.0, t["size_arcmin"].toDouble() / 120.0 + 1.3);    // clear of the target and of the field's half-diagonal (0.77 deg)
    const double daz = std::min(60.0, sep / std::cos(alt * M_PI / 180));
    const QList<std::pair<double, double>> at{{alt, az - daz}, {alt, az + daz}, {alt + sep, az}, {alt - sep, az}};
    call("monitor", {{"auto_stack", false}}); call("target", {{"name", "sky_ref"}});
    QJsonArray files; QString err;
    for (const auto& [a, z] : at) {
        const QJsonObject g = call("goto_altaz", {{"alt_deg", a}, {"az_deg", std::fmod(z + 360.0, 360.0)}, {"wait", true}, {"timeout", 120}}, 150000);
        if (!g["ok"].toBool()) { err = "goto_altaz: " + g["error"].toString(); continue; }
        const QJsonObject f = call("snapshot", {{"exposure", exposure}, {"iso", iso}, {"timeout", int(exposure) + 40}}, (int(exposure) + 60) * 1000);
        if (!f["ok"].toBool() || !f["path"].toString().endsWith(".fits", Qt::CaseInsensitive)) { err = "snapshot: " + f["error"].toString(); continue; }
        files.append(f["path"].toString());
        const QJsonObject rec{{"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"target", t["key"]}, {"file", f["path"].toString()}, {"kind", "glow"},
                              {"exposure", exposure}, {"iso", iso}, {"alt_deg", a}, {"az_deg", std::fmod(z + 360.0, 360.0)}, {"separation_deg", sep}};
        QFile out(originDataDir() + "/sky_refs.jsonl");
        if (out.open(QIODevice::Append)) out.write(QJsonDocument(rec).toJson(QJsonDocument::Compact) + "\n");
    }
    return {{"ok", files.size() >= 3}, {"files", files}, {"alt_deg", alt}, {"separation_deg", sep}, {"error", files.size() >= 3 ? QString() : (err.isEmpty() ? QString("too few frames") : err)}};
}

// Dew watch, every 10 min of a block: the environment sensor (air, dew point, humidity, the corrector's front cell) and the dew heater (Auto/Manual, aggression
// 1-10, output 0-2). The front cell is what fogs: on 2026-11-29, air at the dew point all night (100%), the heater flat out at 2.0 kept it at ~41 C, 33 C clear,
// so the optics stayed dry. A front cell within 2 C of the dew point is a dew risk: the "dew" records say dew_suspected (the frames of that time are suspect), one alert mail.
// The heater at full output with air within 0.5 C of the dew point is logged too (it has no more to give), but not alerted while the front cell is clear.
void dewWatch(const QJsonObject& t)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    if (g_run.lastDewCheck.isValid() && g_run.lastDewCheck.secsTo(now) < 600) return;
    g_run.lastDewCheck = now;
    const QJsonObject last = call("status", {}, 15000)["last"].toObject();
    const QJsonObject env = last["Environment/GetStatus"].toObject(), dh = last["DewHeater/GetStatus"].toObject();
    if (env.isEmpty()) return;
    const double air = env["AmbientTemperature"].toDouble(), dew = env["DewPoint"].toDouble(), hum = env["Humidity"].toDouble();
    const bool hasFront = env.contains("FrontCellTemperature");
    const double front = env["FrontCellTemperature"].toDouble(), level = dh["HeaterLevel"].toDouble(-1);
    const bool risk = hasFront && front - dew < 2.0, heaterFull = level >= 1.95 && air - dew < 0.5;
    QJsonObject rec{{"target", t["key"]}, {"air_c", air}, {"dew_point_c", dew}, {"humidity", hum}, {"heater_level", level}, {"heater_mode", dh["Mode"]}, {"aggression", dh["Aggression"]},
                    {"dew_suspected", risk}, {"heater_full", heaterFull}};
    if (hasFront) { rec["front_cell_c"] = front; rec["front_margin_c"] = front - dew; }
    runLog("dew", rec);
    g_run.dewRisk = risk;
    if (risk && !g_run.dewAlerted) {
        g_run.dewAlerted = true;
        mailAlert("dew risk on the corrector", QString("The corrector's front cell is at %1 C, %2 C above the dew point (%3 C; air %4 C, humidity %5%). The dew heater is %6 at output %7 of 2 (aggression %8). "
                  "The run log's dew records mark the suspect period; check the corrector.").arg(front, 0, 'f', 1).arg(front - dew, 0, 'f', 1).arg(dew, 0, 'f', 1).arg(air, 0, 'f', 1).arg(hum, 0, 'f', 0)
                  .arg(dh["Mode"].toString("unknown")).arg(level, 0, 'f', 2).arg(dh["Aggression"].toInt()));
    }
}

RunResult runTarget(const QJsonObject& t, const QDateTime& endUtc, int depth, bool isOverride)
{
    const QDateTime t0 = QDateTime::currentDateTimeUtc();
    const double exposure = exposureFor(t, t0, t0);      // the rotation limit now; the sequencer's auto exposure follows it through the block
    g_run.ceiling = std::max(1.0, std::floor(g_run.maxExposure * (0.4 + 0.6 * std::clamp(t["faintness"].isDouble() ? t["faintness"].toDouble() : 1.0, 0.0, 1.0))));
    int iso = g_run.iso;
    runLog("start", {{"target", t["key"]}, {"exposure_s", exposure}, {"iso", iso}, {"until", endUtc.toTimeZone(g_run.zone).toString("HH:mm")}, {"backup", depth > 0}, {"override", isOverride}});
    const QJsonObject outer = g_run.current;
    g_run.current = {{"key", t["key"]}, {"name", t["name"]}, {"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}, {"until", endUtc.toString(Qt::ISODate)}, {"override", isOverride}, {"backup", depth > 0}}; writeRunState();
    if (auxDownS() >= 90) {
        const QString bad = auxRecover(t, g_run.darkEnd);
        if (g_run.stop) { g_run.current = outer; return RunResult::Stopped; }
        if (!bad.isEmpty()) { g_run.failReason = "aux bus: " + bad + "; power-cycle the telescope"; g_run.current = outer; return RunResult::Failed; }
    }
    // the telescope must be initialised before a goto: repair it here (raise the tube, initialize; wait for stars while the block lasts) rather than fail the night
    {
        const QString bad = waitForReady(t, endUtc);
        if (g_run.stop) { g_run.current = outer; return RunResult::Stopped; }
        if (g_run.rain) { g_run.current = outer; return RunResult::Rain; }
        if (g_run.replan) { g_run.current = outer; return RunResult::Done; }
        if (!bad.isEmpty()) { g_run.current = outer; g_run.lastSkip = "not initialised: " + bad; runLog("block_skipped", {{"target", t["key"]}, {"why", g_run.lastSkip}}); return RunResult::Skipped; }
    }
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty() && call("status", {}, 10000)["connected"].toBool()) {
        runLog("identity_refused", {{"target", t["key"]}, {"why", who}}); g_run.stop = true; g_run.current = outer; return RunResult::Stopped;
    }
    QJsonObject r = slewTo(t, exposure, iso);
    if (!r["ok"].toBool()) {
        // diagnose before giving up on the target: the link, the initialisation, then one more goto
        runLog("slew_failed", {{"target", t["key"]}, {"error", r["error"]}});
        if (!call("status", {{"fresh", true}}, 20000)["connected"].toBool()) runLog("reconnect", {{"host", g_run.host}, {"ok", waitLink(300, 90)}});
        const QString bad = ensureInitialised(t["key"].toString());
        if (bad.isEmpty() && telescopeIdentityProblem().isEmpty()) { r = slewTo(t, exposure, iso); runLog("slew_retry", {{"target", t["key"]}, {"ok", r["ok"]}, {"error", r["error"]}}); }
        if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed: " + (bad.isEmpty() ? r["error"].toString() : bad)); }
    }
    // a capture that will not start: cancel a stuck one and try again; a camera that stays stuck gets the reboot recovery. "" = capturing again, else why not
    auto recoverCapture = [&](const QString& why) -> QString {
        for (int k = 0; k < 2; ++k) {
            const QJsonObject cc = call("cancel_capture", {{"wait", 30}}, 60000);
            runLog("capture_cancel", {{"target", t["key"]}, {"why", why}, {"cleared", cc["cleared"]}, {"state_now", cc["state_now"]}, {"attempt", k + 1}});
            call("set", {{"exposure", 0.5}, {"iso", iso}}); sleepMs(3000);
            if (startSeq(exposure, iso, endUtc, true)) return QString();
        }
        runLog("camera_hung", {{"target", t["key"]}, {"why", why + "; the capture still will not start after two cancels: rebooting the telescope"}});
        const QString rb = rebootRecover(t);
        if (!rb.isEmpty()) return rb;
        r = slewTo(t, exposure, iso);
        runLog("reboot_recovered", {{"target", t["key"]}, {"goto_ok", r["ok"]}, {"error", r["error"]}});
        if (!r["ok"].toBool()) return "goto after the reboot failed: " + r["error"].toString();
        return startSeq(exposure, iso, endUtc, true) ? QString() : "the capture will not start even after a reboot";
    };
    // a camera fault is the run's to end only when the reboot recovery could not clear it; anything else skips to the next block
    auto captureFailed = [&](const QString& bad) -> RunResult {
        g_run.current = outer;
        if (bad.contains("still in a capture") || bad.contains("will not start even after a reboot") || bad.contains("did not come back") || bad.contains("reboot refused")) {
            g_run.failReason = "camera: " + bad + "; power-cycle the telescope"; runLog("reboot_recovery_failed", {{"target", t["key"]}, {"why", g_run.failReason}}); return RunResult::Failed;
        }
        return backupOrSkip(t, endUtc, depth, "capture: " + bad);
    };
    if (!startSeq(exposure, iso, endUtc, true)) {
        runLog("sequence_start_failed", {{"target", t["key"]}});
        const QString bad = recoverCapture("the sequence would not start");
        if (!bad.isEmpty()) return captureFailed(bad);
    }
    int trailedFrames = 0, regotos = 0; bool defocusIsCloud = false; QDateTime cloudSince, blockCloudStart, lastSkyRef, lastGlowRef; double cloudMinTotal = 0; QDateTime lastTick = QDateTime::currentDateTimeUtc();
    qint64 seq = call("events", {{"since", 1e12}})["next"].toDouble();            // only events from now on
    bool obstructed = false; int failures = 0, blockRestarts = 0;
    while (true) {
        sleepMs(20000);
        const QDateTime now = QDateTime::currentDateTimeUtc();
        writeRunState();
        if (Control k; takeControl(&k)) {
            if (k.action == "stop") { call("sequence", {{"action", "stop"}, {"reason", "stopped from OriginWatch"}}); call("stack", {}, 60000); g_run.stop = true; g_run.current = outer; return RunResult::Stopped; }
            if (k.action == "replan") { call("sequence", {{"action", "stop"}, {"reason", "replanning"}}); call("stack", {}, 60000); g_run.replan = true; g_run.current = outer; return RunResult::Done; }
            if (k.action == "end_override" && isOverride) { call("sequence", {{"action", "stop"}, {"reason", "override ended"}}); call("stack", {}, 60000); runLog("override_end", {{"target", t["key"]}, {"why", "ended from OriginWatch"}}); g_run.current = outer; return RunResult::Done; }
            if (k.action == "override") {
                const QJsonObject ot = overrideTarget(k.req);
                if (!ot["ok"].toBool()) runLog("override_refused", {{"why", ot["error"]}});
                else {
                    call("sequence", {{"action", "stop"}, {"reason", "override: " + ot["key"].toString()}}); call("stack", {}, 60000);
                    if (isOverride) { g_run.current = outer; return runTarget(ot, parseZ(ot["override_until"].toString()), depth, true); }     // a new override replaces this one
                    const RunResult rr = runTarget(ot, parseZ(ot["override_until"].toString()), depth, true);
                    if ((rr != RunResult::Done && rr != RunResult::Skipped) || g_run.replan || g_run.stop) { g_run.current = outer; return rr; }   // a skipped override still resumes this block
                    if (QDateTime::currentDateTimeUtc() < endUtc && QDateTime::currentDateTimeUtc() < g_run.darkEnd) { runLog("resume", {{"target", t["key"]}}); g_run.current = outer; return runTarget(t, endUtc, depth); }
                    g_run.current = outer; return RunResult::Done;
                }
            }
        }
        if (const QJsonObject ex = dueExtra(now); !ex.isEmpty()) {                      // a hand-slotted session is due: hand it the telescope, then resume this block
            call("sequence", {{"action", "stop"}, {"reason", "extra: " + ex["id"].toString()}}); call("stack", {}, 60000);
            runExtra(ex);
            if (g_run.stop) { g_run.current = outer; return RunResult::Stopped; }
            if (QDateTime::currentDateTimeUtc() < endUtc && QDateTime::currentDateTimeUtc() < g_run.darkEnd) { runLog("resume", {{"target", t["key"]}, {"after", ex["id"]}}); g_run.current = outer; return runTarget(t, endUtc, depth); }
            g_run.current = outer; return RunResult::Done;
        }
        if (now >= endUtc.addSecs(isOverride ? 0 : 300) || now >= g_run.darkEnd) { call("sequence", {{"action", "stop"}, {"reason", isOverride ? "override end" : "block end"}}); runLog(isOverride ? "override_end" : "block_end", {{"target", t["key"]}}); g_run.current = outer; return RunResult::Done; }
        if (!g_run.lastForecast.isValid() || g_run.lastForecast.secsTo(now) > 1200) {
            g_run.lastForecast = now;
            if (rainSoon()) { call("sequence", {{"action", "stop"}, {"reason", "rain forecast"}}); runLog("rain_forecast", {{"target", t["key"]}}); g_run.rain = true; return RunResult::Rain; }
        }
        const QJsonObject st = call("sequence", {{"action", "status"}}, 20000);
        if (!st["ok"].toBool()) {
            if (++failures < 3) continue;
            // the daemon stopped answering: restart it (once or twice a night), reconnect, re-initialise if the telescope lost it, and go back to the target
            runLog("server_lost", {{"error", st["error"]}});
            const QString bad = g_run.daemonRestarts++ < 2 ? startDaemon(g_run.host.isEmpty() ? QString("192.168.1.195") : g_run.host) : QString("the daemon was restarted twice tonight already");
            runLog("daemon_restart", {{"ok", bad.isEmpty()}, {"error", bad}, {"count", g_run.daemonRestarts}});
            if (!bad.isEmpty() || !waitLink(300, 60)) { g_run.failReason = "the control daemon stopped answering and could not be brought back: " + (bad.isEmpty() ? QString("no link to the telescope") : bad); g_run.current = outer; return RunResult::Failed; }
            failures = 0;
            const QString ni = ensureInitialised(t["key"].toString());
            if (!ni.isEmpty()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "not initialised after the daemon restart: " + ni); }
            r = slewTo(t, exposure, iso);
            if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed after the daemon restart: " + r["error"].toString()); }
            if (!startSeq(exposure, iso, endUtc, true)) { const QString cb = recoverCapture("the sequence would not start after the daemon restart"); if (!cb.isEmpty()) return captureFailed(cb); }
            continue;
        }
        failures = 0;
        if (auxDownS() >= 90) {
            call("sequence", {{"action", "stop"}, {"reason", "aux bus down"}}); call("stack", {}, 60000);
            const QString bad = auxRecover(t, g_run.darkEnd);
            g_run.current = outer;
            if (g_run.stop) return RunResult::Stopped;
            if (!bad.isEmpty()) { g_run.failReason = "aux bus: " + bad + "; power-cycle the telescope"; return RunResult::Failed; }
            if (QDateTime::currentDateTimeUtc() < endUtc && QDateTime::currentDateTimeUtc() < g_run.darkEnd) { runLog("resume", {{"target", t["key"]}, {"after", "aux bus recovery"}}); return runTarget(t, endUtc, depth, isOverride); }
            return RunResult::Done;
        }
        const QJsonObject s = st["status"].toObject();
        const QJsonObject ev = call("events", {{"since", double(seq)}}, 20000);
        if (ev["ok"].toBool()) { seq = qint64(ev["next"].toDouble()); for (const QJsonValue& v : ev["events"].toArray()) if (v.toObject()["kind"].toString() == "sequence_obstructed") obstructed = true; }
        if (!s["active"].toBool()) {
            const QString why = s["stop_reason"].toString();
            if (why == "end time reached" || why == "block end") return RunResult::Done;
            if (why == "focus drift" && (!g_run.lastRefocus.isValid() || g_run.lastRefocus.secsTo(now) > 1200)) {
                runLog("refocus", {{"target", t["key"]}, {"median_hfr_px", s["focus"].toObject()["median_px"]}, {"baseline_px", s["focus"].toObject()["baseline_px"]}});
                const Cmd* fs = nullptr; for (const Cmd& c : commands()) if (c.name == "focus-sweep") fs = &c;
                Parsed fp; fp.v["span"] = 300; fp.v["step"] = 60; fp.v["frames"] = 2; fp.v["apply"] = true;
                const QJsonObject sw = cmdFocusSweep(fp, *fs);
                runLog("refocus_done", {{"ok", sw["ok"]}, {"best", sw["best"]}}); ++g_run.refocuses; g_run.lastRefocus = QDateTime::currentDateTimeUtc();
                r = call("set", {{"exposure", 0.5}, {"iso", iso}});
            } else {
                runLog("sequence_stopped", {{"target", t["key"]}, {"reason", why}});
                ++g_run.restarts;
                if (++blockRestarts > 6) { call("stack", {}, 60000); g_run.current = outer; return backupOrSkip(t, endUtc, depth, "the sequence keeps stopping: " + why); }
                const QJsonObject stt = call("status", {{"fresh", true}}, 20000);
                if (!stt["connected"].toBool()) {
                    // the server reconnects by itself (5 s after the drop, then every 15 s); ask it directly only if that has not worked within 90 s
                    bool up = waitLink(180, 90);
                    runLog("reconnect", {{"host", g_run.host}, {"ok", up}});
                    if (!up) { up = waitLink(600, 0); runLog("reconnect", {{"host", g_run.host}, {"ok", up}, {"waited_min", 10}}); }
                    if (!up) { g_run.failReason = "the telescope left the network and did not come back within 13 minutes (battery? power?)"; g_run.current = outer; return RunResult::Failed; }
                    // a telescope that dropped off may have restarted: it is then uninitialised and pointing anywhere
                    if (!initialised()) {
                        const QString ni = ensureInitialised(t["key"].toString());
                        if (!ni.isEmpty()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "not initialised after the link came back: " + ni); }
                        r = slewTo(t, exposure, iso);
                        if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed after the link came back: " + r["error"].toString()); }
                    }
                    sleepMs(10000);                                              // let the first statuses arrive before the next capture
                }
                else if (why == "frame never arrived") {
                    // the camera hung mid-capture with the link up (2026-10-28): it ignores new captures until cancelled. Cancel and check; a camera that stays stuck needs a power cycle
                    bool cleared = false;
                    for (int k = 0; k < 2 && !cleared; ++k) {
                        const QJsonObject cc = call("cancel_capture", {{"wait", 30}}, 60000);
                        cleared = cc["cleared"].toBool();
                        runLog("capture_cancel", {{"target", t["key"]}, {"cleared", cleared}, {"state_before", cc["state_before"]}, {"state_now", cc["state_now"]}, {"attempt", k + 1}});
                    }
                    if (!cleared) {
                        runLog("camera_hung", {{"target", t["key"]}, {"why", "the telescope still reports a capture in progress after two cancels: rebooting it"}});
                        const QString bad = rebootRecover(t);
                        if (!bad.isEmpty()) return captureFailed(bad);
                        r = slewTo(t, exposure, iso);
                        runLog("reboot_recovered", {{"target", t["key"]}, {"goto_ok", r["ok"]}, {"error", r["error"]}});
                        if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto after the reboot failed: " + r["error"].toString()); }
                    }
                }
            }
            if (!startSeq(exposure, iso, endUtc, !(why == "focus drift"))) {
                runLog("sequence_restart_failed", {{"target", t["key"]}});
                const QString bad = recoverCapture("the sequence would not restart after: " + why);
                if (!bad.isEmpty()) return captureFailed(bad);
            }
            continue;
        }
        // trailed stars are the mount's fault, not cloud: re-centre with a fresh goto (at most 3 times per block) instead of counting cloud time or leaving for a backup
        const QString lastV = s["last_verdict"].toString();
        // defocused stars: a re-centre (which repeats the telescope's autofocus) first while the sky is clear enough for that autofocus to see stars, then our own focus sweep.
        // Under cloud the sweep comes first. Only a sweep that finds sharp stars is applied; one that cannot says the soft, sparse stars are cloud, and from then on this block's
        // defocused frames run the cloud timer (2026-10-31: moonlit cloud read as "defocused" for 2 h 17 min on M82, which never counted as cloud, so the run never left it)
        bool defocusFix = false;
        if (lastV == "defocused") {
            const QJsonObject nc = Weather::metarNowcast(g_run.o.site.latDeg, g_run.o.site.lonDeg, originDataDir(), 10, nullptr);
            const bool clearish = !nc["ok"].toBool() || nc["cover_pct"].toDouble() < 60;
            defocusFix = !defocusIsCloud;
            // overcast (90% or more reported): no sweep can find sharp stars through it, so the soft, sparse stars are cloud at once (3 Nov 2026: a sweep
            // under 100% cloud on M82); at 66% one found a real focus error the same evening, so the sweep stays for broken cloud
            if (defocusFix && nc["ok"].toBool() && nc["cover_pct"].toDouble() >= 90) {
                defocusIsCloud = true; defocusFix = false;
                runLog("defocus_is_cloud", {{"target", t["key"]}, {"cover_pct", nc["cover_pct"]}});
            }
            if (defocusFix && ++trailedFrames >= 3 && (!clearish || regotos >= 1)) {
                if (g_run.refocuses >= 6) defocusIsCloud = true;                       // tonight's sweeps are used up: treat it as the sky
                else {
                    call("sequence", {{"action", "stop"}, {"reason", "defocused: refocusing"}});
                    runLog("refocus", {{"target", t["key"]}, {"why", regotos >= 1 ? "still defocused after a re-centre" : QString("defocused under %1% cloud: checking focus before calling it cloud").arg(nc["cover_pct"].toInt())}});
                    const Cmd* fs = nullptr; for (const Cmd& c : commands()) if (c.name == "focus-sweep") fs = &c;
                    Parsed fp; fp.v["span"] = 900; fp.v["step"] = 100; fp.v["frames"] = 2; fp.v["exposure"] = 4;      // not "apply": the focuser goes back unless the result is sharp
                    const QJsonObject sw = cmdFocusSweep(fp, *fs);
                    const QJsonObject best = sw["best"].toObject();
                    const bool sharp = sw["ok"].toBool() && best["hfr_px"].toDouble() > 0 && best["hfr_px"].toDouble() <= 4.0 && best["stars"].toInt() >= 15;
                    if (sharp) call("focuser_move", {{"position", best["position"]}, {"max_step", 2100}}, 90000);
                    else defocusIsCloud = true;
                    runLog("refocus_done", {{"ok", sw["ok"]}, {"best", best}, {"applied", sharp}, {"verdict", sharp ? "focus" : "cloud: no sharp stars at any focus"}});
                    ++g_run.refocuses; g_run.lastRefocus = QDateTime::currentDateTimeUtc();
                    trailedFrames = 0; call("set", {{"exposure", 0.5}, {"iso", iso}}); startSeq(exposure, iso, endUtc, true); lastTick = now; continue;
                }
            } else if (defocusFix && trailedFrames >= 3 && clearish && regotos < 3) {
                call("sequence", {{"action", "stop"}, {"reason", "defocused stars: re-centring"}});
                const QJsonObject g = call("goto", {{"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}, {"timeout", 240}}, 300000);
                runLog("regoto", {{"target", t["key"]}, {"why", "defocused stars (the autofocus after the last goto ran without stars)"}, {"ok", g["ok"]}, {"count", ++regotos}});
                trailedFrames = 0; call("set", {{"exposure", 0.5}, {"iso", iso}}); startSeq(exposure, iso, endUtc, true); lastTick = now; continue;
            }
        } else if (lastV == "trailed") {
            if (++trailedFrames >= 2 && regotos >= 3 && !g_run.trailAlerted) {
                // re-gotos have not cured it: tell someone tonight, not in the morning summary (2026-11-29: ten hours of trailed frames, nobody told)
                g_run.trailAlerted = true;
                const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
                mailAlert("stars still trailed after 3 re-gotos", QString("Target %1: every frame trailed, three re-gotos did not help. The mount reports IsTracking %2. "
                          "Check for a snag or a slipping axis; the run carries on.").arg(t["key"].toString(), ms.isEmpty() ? QString("unknown") : ms["IsTracking"].toBool() ? "true" : "false"));
            }
            if (trailedFrames >= 2 && regotos < 3) {
                call("sequence", {{"action", "stop"}, {"reason", "trailed stars: re-centring"}});
                // a mount left with tracking off (an alt-az goto's EnableTracking false outlived a sky reference hop, 2026-11-29) trails at the sidereal rate
                const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
                if (!ms.isEmpty() && !ms["IsTracking"].toBool(true)) runLog("tracking_on", {{"target", t["key"]}, {"ok", call("tracking", {{"enabled", true}})["ok"]}, {"why", "trailed stars and IsTracking false"}});
                const QJsonObject g = call("goto", {{"ra_hours", t["ra_hours"]}, {"dec_deg", t["dec_deg"]}, {"timeout", 240}}, 300000);
                runLog("regoto", {{"target", t["key"]}, {"why", "trailed stars (mount not tracking correctly)"}, {"ok", g["ok"]}, {"count", ++regotos}});
                trailedFrames = 0; call("set", {{"exposure", 0.5}, {"iso", iso}}); startSeq(exposure, iso, endUtc, true); lastTick = now; continue;
            }
        } else if (lastV == "clear" || lastV == "hazy" || lastV == "patchy" || lastV == "moon_glow") { trailedFrames = 0; defocusIsCloud = false; }   // only a good frame clears the count: under cloud "defocused" alternates with "unknown"
        // "reference" (sharp stars that would not register: a bad or stale stack reference) and "focus" frames say nothing about the sky: they do not run the cloud timer (2026-10-13: soft M27 frames
        // read "unknown", counted as cloud, and the supervisor left a clear sky; 6 of that night's 16 switches were of that kind)
        const QString lastCause = s["last"].toObject()["cause"].toString();
        const bool cloudyDefocus = lastV == "defocused" && defocusIsCloud;
        const bool probing = (s["state"].toString() == "probing" || cloudyDefocus) && lastV != "trailed" && (lastV != "defocused" || cloudyDefocus) && lastCause != "reference" && lastCause != "focus";
        const bool undecided = lastV == "defocused" && !defocusIsCloud;                // focus or cloud, not known until the sweep: leave the cloud timer as it is
        if (probing) { if (!cloudSince.isValid()) cloudSince = now; cloudMinTotal += lastTick.secsTo(now) / 60.0; } else if (!undecided) cloudSince = QDateTime();
        lastTick = now;
        dewWatch(t);
        // rain on the radar worth acting on, --rain-stow minutes away or less: stop imaging, tube as near straight up as the firmware goes (82 deg; the alt-az mount cannot track through the
        // zenith, so tracking off), and wait until the radar has been dry for 10 minutes; then back to the target
        if (const RainCall rc = rainCheck(); rc.act && rc.eta <= g_run.rainStowMin) {
            call("sequence", {{"action", "stop"}, {"reason", "rain"}}); call("stack", {}, 60000);
            const QJsonObject m = call("mount_status", {}, 15000)["mount"].toObject();
            const double az = m.isEmpty() ? 180.0 : m["Azm"].toDouble() * 180 / M_PI;
            // the tube really up: on 2026-12-30 the goto straight after stopping the sequence was acknowledged and never ran (TaskController -80), reported ok,
            // and the tube stayed at 53 deg. Settle first, check the altitude after, try twice
            QJsonObject g; double upAlt = -99;
            for (int attempt = 0; attempt < 2 && upAlt < 78; ++attempt) {
                sleepMs(attempt ? 10000 : 4000);
                // 82: the firmware ignores a goto above about 84 deg (85 and 88 refused with TaskController -80, 83 landed at 84.0; tested 2026-12-30)
                g = call("goto_altaz", {{"alt_deg", 82}, {"az_deg", az}, {"wait", true}, {"timeout", 120}}, 150000);
                const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
                if (!ms.isEmpty()) upAlt = ms["Alt"].toDouble() * 180 / M_PI;
            }
            if (upAlt < 78) mailAlert(QString("tube NOT up for the rain (at %1 deg)").arg(upAlt, 0, 'f', 0),
                                      QString("Rain is due and the run tried twice to point the tube straight up, but the mount reads %1 deg altitude (goto: %2). "
                                              "It has stopped imaging; the tube is where it was. Cover the rig or bring it in.").arg(upAlt, 0, 'f', 0).arg(g["error"].toString("reported ok")));
            const QJsonObject tr = call("tracking", {{"enabled", false}}, 15000);
            runLog("rain_stow", {{"target", t["key"]}, {"eta_min", rc.eta}, {"total_mm", rc.r["total_mm"]}, {"heavy_min", rc.r["heavy_min"]}, {"goto_ok", g["ok"]}, {"goto_error", g["error"]},
                                 {"alt_deg", std::round(upAlt * 10) / 10}, {"tracking_off", tr["ok"]}});
            g_run.current["rain"] = "tube up for the rain"; writeRunState("rain");
            QDateTime dry; RunResult out = RunResult::Done; bool resume = false;
            while (true) {
                sleepMs(30000);
                const QDateTime n2 = QDateTime::currentDateTimeUtc();
                Control k;
                if (takeControl(&k)) {
                    if (k.action == "stop") { g_run.stop = true; out = RunResult::Stopped; break; }
                    if (k.action == "replan") { g_run.replan = true; break; }
                }
                if (n2 >= endUtc || n2 >= g_run.darkEnd) break;
                const RainCall w = rainCheck();
                const bool wetSoon = !w.ok || (w.eta >= 0 && w.eta <= 15) || w.r["rain_now_mmh"].toDouble() > 0;     // no radar: stay up
                if (wetSoon) dry = QDateTime(); else if (!dry.isValid()) dry = n2;
                if (dry.isValid() && dry.secsTo(n2) >= 600) { resume = true; break; }
            }
            g_run.current.remove("rain"); writeRunState();
            runLog("rain_stow_end", {{"target", t["key"]}, {"resume", resume}, {"why", resume ? QString("dry for 10 minutes") : g_run.stop ? QString("stop") : g_run.replan ? QString("replan") : QString("block end")}});
            if (!resume) { g_run.current = outer; return out; }
            r = slewTo(t, exposure, iso);
            if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed after the rain: " + r["error"].toString()); }
            if (!startSeq(exposure, iso, endUtc, true)) { const QString cb = recoverCapture("the sequence would not start after the rain"); if (!cb.isEmpty()) return captureFailed(cb); }
            continue;
        }
        // a glow hop (see glowHop): the Moon up, the target judged against the one baseline (no moonless history) and reading moon_glow, or an offsets reference
        // due again (the Moon climbs: every --glow-ref minutes while it lasts)
        {
            const QJsonObject L = s["last"].toObject(); const QString basis = L["glow_basis"].toString();
            const bool moonUp = L["moon_alt_deg"].toDouble() > 0 && L["moon_illumination"].toDouble() > 0.05;
            if (g_run.glowRefMin > 0 && moonUp && !probing && ((basis == "single_baseline" && lastV == "moon_glow") || (basis == "offsets" && (lastV == "clear" || lastV == "hazy" || lastV == "moon_glow")))
                && (!lastGlowRef.isValid() || lastGlowRef.secsTo(now) >= g_run.glowRefMin * 60) && now.secsTo(endUtc) > 600) {
                lastGlowRef = now;
                // the target's own sky just now: the median of its last good-or-moonlit frames at this exposure
                QList<double> tr; const double e = s["exposure"].toDouble(exposure);
                for (const QJsonValue& v : call("analysis", {{"history", 10}}, 15000)["history"].toArray()) {
                    const QJsonObject h = v.toObject(); const QString hv = h["verdict"].toString();
                    if (h["target"].toString() == L["target"].toString(t["key"].toString()) && (hv == "clear" || hv == "hazy" || hv == "moon_glow") && h["sky_rate"].toDouble() > 0) tr << h["sky_rate"].toDouble();
                }
                if (tr.isEmpty() && L["sky_rate"].toDouble() > 0) tr << L["sky_rate"].toDouble();
                std::sort(tr.begin(), tr.end());
                const double targetRate = tr.isEmpty() ? 0 : tr[tr.size() / 2];
                call("sequence", {{"action", "stop"}, {"reason", "glow reference"}}); call("stack", {}, 60000);
                const QJsonObject h = glowHop(t, e, iso);
                r = slewTo(t, exposure, iso);
                QJsonObject gr;
                if (h["ok"].toBool() && targetRate > 0) gr = call("glow_reference", {{"target", t["key"]}, {"files", h["files"]}, {"exposure", e}, {"iso", iso}, {"target_rate", targetRate}}, 60000);
                runLog("glow_ref", {{"target", t["key"]}, {"ok", gr["ok"].toBool()}, {"frames", h["files"].toArray().size()}, {"exposure", e}, {"target_rate", targetRate},
                                    {"offset_sky_rate", gr["offset_sky_rate"]}, {"glare_rate", gr["glare_rate"]}, {"stand_in_moonless_rate", gr["stand_in_moonless_rate"]},
                                    {"error", h["error"].toString().isEmpty() ? gr["error"] : h["error"]}});
                if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed after a glow reference: " + r["error"].toString()); }
                if (!startSeq(exposure, iso, endUtc, true)) { const QString cb = recoverCapture("the sequence would not start after a glow reference"); if (!cb.isEmpty()) return captureFailed(cb); }
                continue;
            }
        }
        // a sky reference hop on a target that fills the field (--sky-ref-size, 50 arcmin, the field's short side; 75 until 2026-11-24, when only M44 qualified
        // and the Double Cluster and M81 + M82, 60 arcmin, did not): at the first good frame, then every --sky-ref minutes of the block
        if (g_run.skyRefMin > 0 && t["size_arcmin"].toDouble() >= g_run.skyRefSize && !probing && (lastV == "clear" || lastV == "hazy" || lastV == "moon_glow")
            && (!lastSkyRef.isValid() || lastSkyRef.secsTo(now) >= g_run.skyRefMin * 60) && now.secsTo(endUtc) > 600) {
            lastSkyRef = now;
            const double e = s["exposure"].toDouble(exposure);
            call("sequence", {{"action", "stop"}, {"reason", "sky reference"}}); call("stack", {}, 60000);
            const QJsonObject h = skyRefHop(t, e, iso);
            runLog("sky_ref", {{"target", t["key"]}, {"ok", h["ok"]}, {"frames", h["frames"]}, {"exposure", e}, {"alt_deg", h["alt_deg"]}, {"daz_deg", h["daz_deg"]}, {"separation_deg", h["separation_deg"]}, {"error", h["error"]}});
            r = slewTo(t, exposure, iso);
            if (!r["ok"].toBool()) { g_run.current = outer; return backupOrSkip(t, endUtc, depth, "goto failed after a sky reference: " + r["error"].toString()); }
            if (!startSeq(exposure, iso, endUtc, true)) { const QString cb = recoverCapture("the sequence would not start after a sky reference"); if (!cb.isEmpty()) return captureFailed(cb); }
            continue;
        }
        // a high ISO whose dark baseline was never learned reads as cloud on a clear forecast: fall back once to ISO 200
        if (!g_run.isoFallbackDone && iso > 200 && s["frames"].toInt() >= 6 && s["good"].toInt() == 0 && !obstructed) {
            QVector<Weather::Hour> hrs; Weather::fetch(g_run.o.site.latDeg, g_run.o.site.lonDeg, 2, 60, originDataDir(), &hrs);
            const Weather::Hour* h = Weather::at(hrs, now);
            if (!h || h->quality >= 0.8) {
                g_run.isoFallbackDone = true; iso = 200;
                call("sequence", {{"action", "stop"}, {"reason", "iso fallback"}});
                runLog("iso_fallback", {{"from", g_run.iso}, {"to", 200}, {"why", "6 bad frames at the start while the forecast is clear"}});
                call("set", {{"exposure", 0.5}, {"iso", iso}});
                startSeq(exposure, iso, endUtc, true); continue;
            }
        }
        QString reason;
        if (obstructed) reason = "obstruction";
        else if (cloudSince.isValid() && cloudSince.secsTo(now) / 60.0 >= g_run.patienceMin) reason = QString("cloud for %1 min").arg(int(cloudSince.secsTo(now) / 60));
        if (isOverride && !reason.isEmpty()) {                                          // the user chose this target: wait out cloud; an obstruction will not clear
            if (!obstructed) { cloudSince = now; continue; }
            call("sequence", {{"action", "stop"}, {"reason", "override: obstructed"}}); runLog("override_end", {{"target", t["key"]}, {"why", "obstruction"}}); g_run.current = outer; return RunResult::Done;
        }
        if (!isOverride && cloudMinTotal >= g_run.giveUpMin && reason.isEmpty()) { call("sequence", {{"action", "stop"}, {"reason", "cloud give-up"}}); runLog("give_up", {{"target", t["key"]}, {"cloud_min", cloudMinTotal}}); return RunResult::Done; }
        if (reason.isEmpty()) continue;

        // switch: pick a backup far from here in the sky
        const QJsonObject mount = call("mount_status", {}, 15000)["mount"].toObject();
        g_run.tried.append(t["key"].toString());
        const QJsonObject bk = Planner::backupTargets(g_run.o, mount["Ra"].toDouble() * 12 / M_PI, mount["Dec"].toDouble() * 180 / M_PI, now, 40, 3, 45, g_run.tried);
        const QJsonArray list = bk["backups"].toArray();
        if (list.isEmpty()) {
            runLog("no_backup", {{"target", t["key"]}, {"reason", reason}});
            if (obstructed) { call("sequence", {{"action", "stop"}, {"reason", "obstructed, no backup"}}); return RunResult::Done; }
            cloudSince = now; continue;                                                  // cloud: keep waiting
        }
        const QJsonObject next = list.first().toObject();
        call("sequence", {{"action", "stop"}, {"reason", "switching target: " + reason}}); call("stack", {}, 60000);
        runLog("switch", {{"from", t["key"]}, {"to", next["key"]}, {"reason", reason}, {"separation_deg", next["separation_deg"]}}); ++g_run.switches;
        return runTarget(next, endUtc, depth + 1);
    }
}

// the morning summary of an unattended night, from the decision log and the stacks the server reports
void mailRunSummary(const QString& outcome, const QString& night)
{
    QString body = QString("Unattended night %1: %2.\n\nBlocks run: %3 (skipped: %8), target switches: %4, refocuses: %5, restarts: %6, telescope reboots: %7, initializes: %9, tube raises: %10, daemon restarts: %11.\n\nWhat it did (local time):\n")
                       .arg(night, outcome).arg(g_run.blocksDone).arg(g_run.switches).arg(g_run.refocuses).arg(g_run.restarts).arg(g_run.reboots).arg(g_run.skips).arg(g_run.inits).arg(g_run.raises).arg(g_run.daemonRestarts);
    for (const QJsonValue& v : g_run.decisions) {
        const QJsonObject d = v.toObject(); QStringList bits;
        for (auto it = d.constBegin(); it != d.constEnd(); ++it)
            if (it.key() != "time" && it.key() != "decision" && !it.value().isObject() && !it.value().isArray() && !it.value().isNull()) bits << it.key() + "=" + (it.value().isString() ? it.value().toString() : QString::number(it.value().toDouble(), 'g', 6));
        body += QString("  %1  %2  %3\n").arg(parseZ(d["time"].toString().left(19) + "Z").toTimeZone(g_run.zone).toString("HH:mm"), d["decision"].toString(), bits.join("  "));
    }
    const QJsonObject st = call("sequence", {{"action", "status"}}, 20000)["status"].toObject();
    if (!st.isEmpty()) body += QString("\nLast sequence: %1 frames, %2 good.\n").arg(st["frames"].toInt()).arg(st["good"].toInt());
    body += "\n" + trackRecordLine(forecastAccuracy()) + "\n";
    body += "\nFull log: " + g_run.logPath + "\nStacks: " + originDataDir() + "/stacks\nThe telescope was parked on Polaris. Put it away when convenient.\n";
    const QJsonObject r = Mail::send(QString("[Origin] night %1: %2").arg(night, outcome), body);
    note({{"summary_mail", r["ok"]}, {"error", r["error"]}});
}

// The run calls the survey itself in twilight: g_surveyInRun lets it past the "a run holds the telescope" refusal, g_surveyAbort is asked before each sample
// (the run's stop, replan and rain checks) and keeps run_state.json fresh.
bool g_surveyInRun = false;
std::function<bool()> g_surveyAbort;
QJsonObject cmdSurvey(const Parsed& p, const Cmd& c);
QJsonObject cmdPlanets(const Parsed& p, const Cmd& c);
bool g_planetsInRun = false;
QString flatsRequestPath();
QJsonObject darkSkyCheck(const Astro::Site& site, const QString& horizonFile, double maxMinutes);
const Cmd* findCmd(const QString& name) { for (const Cmd& k : commands()) if (k.name == name) return &k; return nullptr; }

QJsonObject cmdRun(const Parsed& p, const Cmd& c)
{
    if (!p.v.contains("dry-run") && !p.v.contains("unattended")) return failure("run takes over the night and slews the telescope; add --unattended to confirm (or --dry-run to see the plan)");
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    if (!p.v.contains("min-quality")) o.minQuality = 0.2;      // the forecast is a soft prior here: only write off hours that are clearly hopeless, the sky monitor and backups handle the rest
    const QJsonObject S = Planner::schedule(o);
    if (!S["ok"].toBool()) return S;
    if (p.v.contains("dry-run")) { QJsonObject d{{"ok", true}, {"dry_run", true}, {"plan", S["plan"]}, {"weather", S["weather"]}}; if (!g_wx.isEmpty()) d["forecast"] = g_wx; return d; }
    if (S["plan"].toArray().isEmpty()) {                                            // no dark blocks left, but the dawn planets may still be ahead: run for those alone
        const QJsonObject dw = S["twilight_planets"].toObject()["dawn"].toObject(); const QString tp = str(p, "twilight-planets", "on");
        const bool dawnOnly = (tp == "on" || tp == "dawn") && !dw["planets"].toArray().isEmpty() && parseZ(dw["end"].toString()) > QDateTime::currentDateTimeUtc();
        if (!dawnOnly) return failure("nothing observable tonight (see schedule); stay parked");
    }
    const QJsonObject pg = call("ping", {}, 5000);
    if (!pg["ok"].toBool()) return pg;
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) return failure(who);

    g_run = RunState();
    g_run.o = o; g_run.zone = QTimeZone(o.timeZone.toUtf8()); g_run.darkEnd = parseZ(S["dark_end"].toString());
    g_stopForRain = p.v.contains("stop-for-rain"); g_run.mail = p.v.contains("mail");
    g_run.maxExposure = num(p, c, "max-exposure"); g_run.iso = int(num(p, c, "iso")); g_run.patienceMin = num(p, c, "cloud-patience"); g_run.giveUpMin = num(p, c, "give-up"); g_run.skyRefMin = num(p, c, "sky-ref"); g_run.glowRefMin = num(p, c, "glow-ref"); g_run.rainWatch = str(p, "rain-watch", "on") != "off"; g_run.rainMm = num(p, c, "rain-mm"); g_run.rainRate = num(p, c, "rain-rate");
    g_run.rainHeavyMin = num(p, c, "rain-heavy"); g_run.rainWarnMin = num(p, c, "rain-warn"); g_run.rainStowMin = num(p, c, "rain-stow"); g_run.skyRefSize = num(p, c, "sky-ref-size");
    g_run.host = p.v.contains("connect") ? str(p, "connect") : call("status", {}, 10000)["host"].toString();
    g_run.logPath = originDataDir() + "/run_" + S["night"].toString().remove('-') + ".jsonl";
    g_run.args = p; g_run.cmd = &c; g_run.night = S["night"].toString(); g_run.plan = S["plan"].toArray();
    g_run.controlDone = qint64(readJsonFile(controlPath())["id"].toDouble());       // requests written before this run are not for it
    runLog("run_start", {{"night", S["night"]}, {"blocks", S["plan"].toArray().size()}, {"iso", g_run.iso}, {"max_exposure", g_run.maxExposure}});
    writeRunState("starting");
    // the firmware's own autofocus off: after a goto it takes the camera for minutes and has left the focus worse (12 Nov 00:19, 13 Nov 17:45, the first mosaic visit
    // lost); focus is the host's job here (temperature table, live tweak). Found switched back on on 13 Nov, so it is set at every run start.
    { const QJsonObject af = call("focuser_autofocus", {{"after_goto", false}, {"temperature", false}}, 20000);
      runLog("firmware_autofocus_off", {{"ok", af["ok"]}, {"error", af["error"]}, {"settings", af["settings"]}}); }

    // a request that arrives between blocks (waiting for a block to start, or for dusk)
    auto between = [&]() -> RunResult {
        if (const QJsonObject ex = dueExtra(QDateTime::currentDateTimeUtc()); !ex.isEmpty()) { runExtra(ex); return g_run.stop ? RunResult::Stopped : RunResult::Done; }
        Control k; if (!takeControl(&k)) return RunResult::Done;
        if (k.action == "stop") { g_run.stop = true; return RunResult::Stopped; }
        if (k.action == "replan") { g_run.replan = true; return RunResult::Done; }
        if (k.action == "override") {
            if (!tooEarlyToSlew(str(p, "not-before", "dusk"), g_run.o.site).isEmpty()) { runLog("override_refused", {{"why", "too early to slew"}}); return RunResult::Done; }
            const QJsonObject ot = overrideTarget(k.req);
            if (!ot["ok"].toBool()) { runLog("override_refused", {{"why", ot["error"]}}); return RunResult::Done; }
            return runTarget(ot, parseZ(ot["override_until"].toString()), 0, true);
        }
        return RunResult::Done;
    };
    auto idle = [&](const QString& why) { g_run.current = {{"waiting", why}}; writeRunState("waiting"); };
    // planets in a twilight window (see planets): until `until`, with the run's control requests honoured between frames
    const QString tpMode = str(p, "twilight-planets", "on");
    auto twilightPlanets = [&](const char* which, const QDateTime& until) {
        const Cmd* pc = findCmd("planets");
        const double minutes = QDateTime::currentDateTimeUtc().secsTo(until) / 60.0;
        if (!pc || minutes < 3) return;
        QStringList a{"--max-minutes", QString::number(minutes - 2, 'f', 1)};
        for (const char* k : {"planets", "planet-sun", "horizon", "lat", "lon"}) if (p.v.contains(k)) a << QString("--") + k << str(p, k);
        const Parsed pp = parseArgs(*pc, a);
        if (!pp.error.isEmpty()) { runLog("twilight_planets", {{"window", which}, {"error", pp.error}}); return; }
        g_run.current = {{"planets", QString("%1 twilight planets until %2").arg(which, until.toTimeZone(g_run.zone).toString("HH:mm"))}};
        writeRunState("planets"); runLog("twilight_planets_start", {{"window", which}, {"until", until.toString(Qt::ISODate)}});
        g_planetsInRun = true;
        g_surveyAbort = [&]() { writeRunState("planets"); const RunResult r = between(); return g_run.stop || g_run.replan || r == RunResult::Rain || r == RunResult::Failed || QDateTime::currentDateTimeUtc() >= until; };
        const QJsonObject pr = cmdPlanets(pp, *pc);
        g_planetsInRun = false; g_surveyAbort = nullptr;
        QJsonArray brief; for (const QJsonValue& v : pr["shot"].toArray()) { const QJsonObject x = v.toObject(); brief.append(QJsonObject{{"name", x["name"]}, {"frames", x["frames"]}, {"exposure_s", x["exposure_s"]}, {"error", x["error"]}}); }
        runLog("twilight_planets", {{"window", which}, {"ok", pr["ok"]}, {"error", pr["error"]}, {"shot", brief}, {"skipped", pr["skipped"]}});
    };
    const QJsonObject tpWin = S["twilight_planets"].toObject();
    // the slew guard is the Sun at -12 for deep-sky work; planets may go earlier, but never before a clock-time --not-before
    auto clockAllows = [&]() { const QString nb = str(p, "not-before", "dusk"); return !nb.contains(':') || tooEarlyToSlew(nb, g_run.o.site).isEmpty(); };

    RunResult res = RunResult::Done;
    for (int i = 0; i < g_run.plan.size() && !g_run.stop; ++i) {
        if (g_run.replan) {                                                            // the boosts or the skip list changed: plan the rest of the night again
            g_run.replan = false;
            Planner::Options no = plannerOptions(g_run.args, *g_run.cmd); no.date = Planner::currentNightDate(no.timeZone);
            if (!g_run.args.v.contains("min-quality")) no.minQuality = 0.2;
            const QJsonObject NS = Planner::schedule(no);
            if (NS["ok"].toBool()) {
                QJsonArray rest; const QDateTime now = QDateTime::currentDateTimeUtc();
                for (const QJsonValue& bv : NS["plan"].toArray()) if (parseZ(bv.toObject()["end"].toString()) > now) rest.append(bv);
                g_run.o = no; g_run.plan = rest; i = 0;
                runLog("replanned", {{"blocks", rest.size()}, {"skip", QJsonArray::fromStringList(no.skip)}});
                if (rest.isEmpty()) break;
            } else runLog("replan_failed", {{"error", NS["error"]}});
        }
        g_run.block = i;
        const QJsonObject b = g_run.plan[i].toObject();
        const QDateTime start = parseZ(b["start"].toString()), end = parseZ(b["end"].toString()).addSecs(300);
        QDateTime now = QDateTime::currentDateTimeUtc();
        if (now >= end) continue;
        bool restart = false;
        while (now < start && now < g_run.darkEnd) {
            const double leftMin = now.secsTo(start) / 60.0;
            // dusk planets: once, while the Sun is inside the planet window (the survey takes the rest of the twilight from -12 on)
            static bool duskPlanets = false;
            if (!duskPlanets && (tpMode == "on" || tpMode == "dusk") && tpWin["dusk"].toObject().contains("end") && clockAllows()) {
                const QJsonObject w = tpWin["dusk"].toObject(); const QDateTime ws = parseZ(w["start"].toString()), we = std::min(parseZ(w["end"].toString()), start.addSecs(-4 * 60));
                if (now >= we || w["planets"].toArray().isEmpty()) duskPlanets = true;
                else if (now >= ws) {
                    duskPlanets = true; twilightPlanets("dusk", we); now = QDateTime::currentDateTimeUtc();
                    if (g_run.stop || g_run.replan) { restart = true; break; }
                    continue;
                }
            }
            // twilight survey: once a night, as soon as the slew guard allows, when at least 8 minutes are left before the block. "Once a night" is the night's
            // run log, not this process: a relaunched run (after a planet session, 30 Dec 2026) surveyed again in full darkness
            static bool surveyed = [] {
                QFile lf(g_run.logPath);
                if (lf.open(QIODevice::ReadOnly)) while (!lf.atEnd()) {
                    const QJsonObject o = QJsonDocument::fromJson(lf.readLine()).object();
                    if (o["decision"].toString() == "twilight_survey" && o["ok"].toBool()) { runLog("twilight_survey_skipped", {{"why", "already surveyed tonight, " + o["time"].toString()}}); return true; }
                }
                return false;
            }();
            if (!surveyed && str(p, "twilight-survey", "on") != "off" && leftMin >= 8 && tooEarlyToSlew(str(p, "not-before", "dusk"), g_run.o.site).isEmpty()) {
                surveyed = true;
                const Cmd* sc = findCmd("survey");
                const double minutes = leftMin - 4;                                     // 4 minutes in hand for the slew to the first target
                const int samples = std::clamp(int(minutes / 1.4), 3, 30);              // a sample is a goto and two or three short frames: ~1.4 min
                Parsed sp = sc ? parseArgs(*sc, {"--max-minutes", QString::number(minutes, 'f', 1), "--samples", QString::number(samples)}) : Parsed{};
                if (sc && sp.error.isEmpty()) {
                    g_run.current = {{"surveying", QString("twilight obstruction survey, %1 places, until %2").arg(samples).arg(now.addSecs(qint64(minutes * 60)).toTimeZone(g_run.zone).toString("HH:mm"))}};
                    writeRunState("surveying"); runLog("twilight_survey_start", {{"samples", samples}, {"max_minutes", minutes}});
                    g_surveyInRun = true;
                    g_surveyAbort = [&]() { writeRunState("surveying"); const RunResult r = between(); return g_run.stop || g_run.replan || r == RunResult::Rain || r == RunResult::Failed; };
                    const QJsonObject sv = cmdSurvey(sp, *sc);
                    g_surveyInRun = false; g_surveyAbort = nullptr;
                    runLog("twilight_survey", {{"ok", sv["ok"]}, {"sampled", sv["sampled"]}, {"obstructed", sv["obstructed"]}, {"error", sv["error"]}, {"file", "survey_" + QString(g_run.night).remove('-') + ".json"}});
                    if (sv["ok"].toBool() && sv["obstructed"].toInt() > 0) g_run.replan = true;   // new obstruction evidence: plan the rest of the night again
                    now = QDateTime::currentDateTimeUtc();
                    if (g_run.stop || g_run.replan) { restart = true; break; }
                    continue;
                }
            }
            idle(QString("next block %1 at %2").arg(b["key"].toString(), start.toTimeZone(g_run.zone).toString("HH:mm")));
            sleepMs(30000); res = between(); now = QDateTime::currentDateTimeUtc();
            if (g_run.stop || g_run.replan || res == RunResult::Rain || res == RunResult::Failed) { restart = true; break; }
        }
        if (restart) { if (g_run.replan) { --i; continue; } break; }
        { const QString early = tooEarlyToSlew(str(p, "not-before", "dusk"), g_run.o.site);
          if (!early.isEmpty()) { runLog("too_early", {{"why", early}}); idle("too early: " + early);
                                  while (!tooEarlyToSlew(str(p, "not-before", "dusk"), g_run.o.site).isEmpty() && QDateTime::currentDateTimeUtc() < g_run.darkEnd) { sleepMs(30000); between(); if (g_run.stop || g_run.replan) break; }
                                  now = QDateTime::currentDateTimeUtc(); } }
        if (g_run.stop) break;
        if (g_run.replan) { --i; continue; }
        if (now >= g_run.darkEnd) break;
        {   // dark-sky check: the first block of a moonless night, when the last check is old enough
            static bool darkChecked = false;
            const QDateTime t = QDateTime::currentDateTimeUtc();
            const bool moonless = Astro::moonAltitude(g_run.o.site, t) < -5 && Astro::moonAltitude(g_run.o.site, t.addSecs(900)) < -5;
            const bool sunDown = Astro::altAz(Astro::sunPosition(t), g_run.o.site, t).alt < -18;
            if (!darkChecked && str(p, "dark-sky-check", "off") == "on" && moonless && sunDown && t.secsTo(end) > 30 * 60) {
                darkChecked = true;
                QDate last; for (const QFileInfo& fi : QDir(originDataDir()).entryInfoList({"sky_survey_*.json"}, QDir::Files))
                    { const QDate d = QDate::fromString(fi.baseName().section('_', -1), "yyyyMMdd"); if (d.isValid() && (!last.isValid() || d > last)) last = d; }
                const QDate tonight = QDate::fromString(g_run.night, Qt::ISODate);
                if (!last.isValid() || last.daysTo(tonight) >= num(p, c, "dark-sky-every")) {
                    g_run.current = {{"surveying", "dark-sky check of the glare map, ~6 min"}}; writeRunState("surveying"); runLog("dark_sky_check_start", {{"last", last.toString(Qt::ISODate)}});
                    g_surveyAbort = [&]() { writeRunState("surveying"); const RunResult r = between(); return g_run.stop || g_run.replan || r == RunResult::Rain || r == RunResult::Failed; };
                    const QJsonObject dc = darkSkyCheck(g_run.o.site, g_run.o.horizonFile, 7);
                    g_surveyAbort = nullptr;
                    runLog("dark_sky_check", {{"ok", dc["ok"]}, {"recorded", dc["recorded"]}, {"error", dc["error"]}, {"skipped", dc["skipped"]}, {"file", "sky_survey_" + QString(g_run.night).remove('-') + ".json"}});
                    if (dc["recorded"].toInt() > 0) g_run.replan = true;     // the glare map may have changed: plan the rest of the night again
                    if (g_run.stop) break;
                    if (g_run.replan) { --i; continue; }
                }
            }
        }
        g_run.tried = QStringList{b["key"].toString()};
        res = runTarget(b, end, 0);
        ++g_run.blocksDone;
        if (res == RunResult::Skipped) {
            // a block that could not be observed does not end the night; the same trouble three blocks running does (it will not fix itself)
            ++g_run.skips;
            static QString prevKind; const QString kind = g_run.lastSkip.section(':', 0, 0);
            g_run.skipStreak = kind == prevKind ? g_run.skipStreak + 1 : 1; prevKind = kind;
            if (g_run.skipStreak >= 3) { g_run.failReason = "three blocks in a row could not be observed: " + g_run.lastSkip; res = RunResult::Failed; break; }
            res = RunResult::Done;
        } else g_run.skipStreak = 0;
        if (res == RunResult::Rain || res == RunResult::Failed || res == RunResult::Stopped) break;
        if (g_run.replan) { --i; continue; }
        g_run.tried.clear();
    }
    if (res == RunResult::Done && !g_run.stop && (tpMode == "on" || tpMode == "dawn") && tpWin["dawn"].toObject().contains("start") && !tpWin["dawn"].toObject()["planets"].toArray().isEmpty()) {
        // dawn planets: after the last block, from the low end of the window; with dawn flats pending only the first half (to about -9 deg), the flats need the rest
        const QJsonObject w = tpWin["dawn"].toObject(); const QDateTime ws = parseZ(w["start"].toString()); QDateTime we = parseZ(w["end"].toString());
        if (!readJsonFile(flatsRequestPath()).isEmpty()) we = ws.addSecs(ws.secsTo(we) / 2);
        while (QDateTime::currentDateTimeUtc() < ws && QDateTime::currentDateTimeUtc() < we && !g_run.stop) {
            idle(QString("dawn planets from %1").arg(ws.toTimeZone(g_run.zone).toString("HH:mm")));
            sleepMs(30000); const RunResult r = between(); if (r == RunResult::Rain || r == RunResult::Failed) { res = r; break; }
        }
        if (res == RunResult::Done && !g_run.stop && QDateTime::currentDateTimeUtc() < we) twilightPlanets("dawn", we);
    }
    if (res == RunResult::Done && !g_run.stop) { const QJsonObject fl = dawnFlats(); if (!fl.isEmpty()) note({{"dawn_flats", fl}}); }
    const bool parkIt = !g_run.stop || readJsonFile(controlPath())["park"].toBool(true);
    const QJsonObject park = parkIt ? cmdPark() : QJsonObject{{"ok", true}, {"skipped", "stopped from OriginWatch without parking"}};
    const QString outcome = g_run.stop ? "stopped" : res == RunResult::Done ? "complete" : res == RunResult::Rain ? "rain" : "failed";
    runLog("parked", {{"ok", park["ok"]}, {"outcome", outcome}, {"parked", parkIt}});
    runLog("run_end", {{"outcome", outcome}, {"reason", g_run.failReason}, {"skips", g_run.skips}, {"inits", g_run.inits}});
    g_run.current = {{"finished", outcome}}; writeRunState("finished");
    if (p.v.contains("mail")) mailRunSummary(g_run.stop ? "stopped from OriginWatch" : res == RunResult::Done ? "complete" : res == RunResult::Rain ? "stopped for rain" : "stopped after a failure: " + (g_run.failReason.isEmpty() ? QString("see the log") : g_run.failReason), S["night"].toString());
    // a failed run hands straight back to autorun (once this process has gone) instead of waiting up to 10 minutes for the next cron tick; autorun decides whether to relaunch
    if (res == RunResult::Failed && !g_run.stop && p.v.contains("unattended") && QDateTime::currentDateTimeUtc() < g_run.darkEnd.addSecs(-3600)) {
        const QString sh = QString("sleep 20; ORIGIN_CONTROL_PORT=%1 '%2' autorun >> \"$HOME/.cache/origin-autorun.log\" 2>&1").arg(g_port).arg(QCoreApplication::applicationFilePath());
        QProcess::startDetached("sh", {"-c", sh});
        note({{"handed_to_autorun", true}});
    }
    return {{"ok", res != RunResult::Failed}, {"outcome", g_run.stop ? "stopped from OriginWatch" : res == RunResult::Done ? "complete" : res == RunResult::Rain ? "stopped: rain forecast" : "stopped: failure"}, {"reason", g_run.failReason}, {"blocks_run", g_run.blocksDone},
            {"switches", g_run.switches}, {"refocuses", g_run.refocuses}, {"log", g_run.logPath}, {"parked", parkIt && park["ok"].toBool()}};
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// goto-altaz: horizontal position -> J2000 RA/Dec for now -> the ordinary, bounded goto. (No rate slews: they cannot be bounded.)
// ---------------------------------------------------------------------------------------------------------------------------------------
bool readAltAz(double* altDeg, double* azDeg)
{
    const QJsonObject m = call("mount_status", {{"fresh", true}}, 15000);
    if (!m["ok"].toBool()) return false;
    *altDeg = m["mount"].toObject()["Alt"].toDouble() * 180.0 / M_PI; *azDeg = m["mount"].toObject()["Azm"].toDouble() * 180.0 / M_PI;
    return true;
}


QJsonObject gotoAltAz(double alt, double az, const Astro::Site& site, int timeoutS)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const Astro::Equatorial eq = Astro::altAzToJ2000(alt, az, site, now);
    const Astro::AltAz chk = Astro::altAz(eq, site, now);               // round trip: must land on the requested position
    if (std::abs(chk.alt - alt) > 0.1 || std::abs(std::remainder(chk.az - az, 360.0)) > 0.1) return failure(QString("alt/az conversion check failed (%1,%2 -> %3,%4)").arg(alt).arg(az).arg(chk.alt).arg(chk.az));
    if (alt < 20) return failure("refusing a target below 20 deg altitude");
    QJsonObject r = call("goto", {{"ra_hours", eq.raHours}, {"dec_deg", eq.decDeg}, {"timeout", timeoutS}}, (timeoutS + 60) * 1000);
    r["requested_alt"] = alt; r["requested_az"] = az; r["ra_hours"] = eq.raHours; r["dec_deg"] = eq.decDeg;
    return r;
}

QJsonObject cmdGotoAltAz(const Parsed& p, const Cmd& c)
{
    if (!p.v.contains("az")) return failure("give --az (and optionally --alt)");
    return gotoAltAz(num(p, c, "alt"), num(p, c, "az"), Astro::Site{num(p, c, "lat"), num(p, c, "lon")}, int(num(p, c, "timeout")));
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// body / goto-body: planets, Sun and Moon from JPL DE440 (CSPICE). The reference for planet coordinates.
// ---------------------------------------------------------------------------------------------------------------------------------------
// Asteroids and comets fetched with tools/fetch_spk.py (DATA/spk/<name>.json + .bsp): each answers to its full name ("363790 (2005 JE46)"), its file
// name (363790_2005_JE46) and its number or first word (363790). Returns the main names loaded.
QStringList loadSpkBodies()
{
    QStringList out;
    for (const QFileInfo& f : QDir(originDataDir() + "/spk").entryInfoList({"*.json"}, QDir::Files, QDir::Name)) {
        const QJsonObject j = readJsonFile(f.absoluteFilePath());
        const QString name = j["name"].toString(), file = j["file"].toString(); const int id = j["naif_id"].toInt();
        if (name.isEmpty() || file.isEmpty() || !id) continue;
        QString err;
        if (Ephemeris::loadSmallBody({name, f.completeBaseName(), name.section(' ', 0, 0), j["query"].toString()}, file, id, &err)) out << name;
        else note({{"spk", f.fileName()}, {"error", err}});
    }
    return out;
}

QJsonObject bodyJson(const QString& name, const Astro::Site& site, const QDateTime& t)
{
    Astro::BodyView b;
    if (!Astro::bodyPosition(name, site, t, &b)) return {{"name", name}, {"ok", false}};
    const Astro::AltAz aa = Astro::altAz(b.eq, site, t);
    return {{"name", name}, {"ok", true}, {"ra_hours", b.eq.raHours}, {"dec_deg", b.eq.decDeg}, {"alt_deg", aa.alt}, {"az_deg", aa.az}, {"distance_au", b.distKm / 149597870.7},
            {"elongation_deg", b.elongationDeg}, {"phase_angle_deg", b.phaseAngleDeg}, {"illumination", b.illumination}};
}

QJsonObject cmdBody(const Parsed& p, const Cmd& c)
{
    if (!Ephemeris::available()) return failure("SPICE is not active: " + Ephemeris::description());
    loadSpkBodies();
    const Astro::Site site{num(p, c, "lat"), num(p, c, "lon")}; const QDateTime now = QDateTime::currentDateTimeUtc();
    const QStringList names = p.v.contains("name") ? QStringList{str(p, "name").toLower()} : Ephemeris::bodyNames();
    const double hours = num(p, c, "hours"); const int step = std::max(1, int(num(p, c, "step")));
    QJsonArray out; QString text;
    for (const QString& n : names) {
        QJsonObject b = bodyJson(n, site, now);
        if (!b["ok"].toBool()) return failure("unknown body " + n + " (try: " + Ephemeris::bodyNames().join(", ") + ")");
        if (hours > 0) {
            QJsonArray rows;
            for (int m = 0; m <= int(hours * 60); m += step) { const QDateTime t = now.addSecs(m * 60); const QJsonObject r = bodyJson(n, site, t); rows.append(QJsonObject{{"utc", t.toString(Qt::ISODate)}, {"ra_hours", r["ra_hours"]}, {"dec_deg", r["dec_deg"]}, {"alt_deg", r["alt_deg"]}, {"az_deg", r["az_deg"]}}); }
            b["track"] = rows;
        }
        text += QString("%1  RA %2 h  Dec %3  alt %4  az %5  %6 AU  elong %7  illum %8%\n").arg(n, -8).arg(b["ra_hours"].toDouble(), 0, 'f', 5).arg(b["dec_deg"].toDouble(), 0, 'f', 4).arg(b["alt_deg"].toDouble(), 0, 'f', 1)
                    .arg(b["az_deg"].toDouble(), 0, 'f', 1).arg(b["distance_au"].toDouble(), 0, 'f', 3).arg(b["elongation_deg"].toDouble(), 0, 'f', 1).arg(b["illumination"].toDouble() * 100, 0, 'f', 0);
        out.append(b);
    }
    QJsonObject r{{"ok", true}, {"time_utc", now.toString(Qt::ISODate)}, {"ephemeris", Ephemeris::description()}, {"bodies", out}};
    if (p.v.contains("text")) r["text"] = text;
    return r;
}

QJsonObject cmdGotoBody(const Parsed& p, const Cmd& c)
{
    const QString name = str(p, "name").toLower();
    if (name == "sun") return failure("refusing to point the telescope at the Sun");
    if (!Ephemeris::available()) return failure("SPICE is not active: " + Ephemeris::description());
    loadSpkBodies();
    const Astro::Site site{num(p, c, "lat"), num(p, c, "lon")}; const QDateTime now = QDateTime::currentDateTimeUtc();
    Astro::BodyView b;
    if (!Astro::bodyPosition(name, site, now, &b)) return failure("unknown body " + name + " (try: " + Ephemeris::bodyNames().join(", ") + ")");
    const Astro::AltAz aa = Astro::altAz(b.eq, site, now);
    if (aa.alt < 20) return failure(QString("%1 is at altitude %2 deg: refusing a target below 20 deg").arg(name).arg(aa.alt, 0, 'f', 1));
    const Astro::Equatorial sun = Astro::sunPosition(now);
    if (Astro::separationDeg(b.eq, sun) < 5.0) return failure(QString("%1 is only %2 deg from the Sun: refusing").arg(name).arg(Astro::separationDeg(b.eq, sun), 0, 'f', 1));
    const int timeoutS = int(num(p, c, "timeout"));
    QJsonObject r = call("goto", {{"ra_hours", b.eq.raHours}, {"dec_deg", b.eq.decDeg}, {"timeout", timeoutS}}, (timeoutS + 60) * 1000);
    r["body"] = bodyJson(name, site, now); r["ra_hours"] = b.eq.raHours; r["dec_deg"] = b.eq.decDeg;
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// planets: short frames of the bright planets, for the twilight the deep-sky plan cannot use. At the RASA's 1.48"/px a planet is small (Jupiter ~30 px,
// Mars ~6-10 px), so this is a record shot with the moons, not high-resolution work. 12 Dec 2026 by hand: Jupiter at 3 ms ISO 100 peaked at 33,700 ADU
// unsaturated and showed belts faintly; at 0.5 s two moons showed beside the overexposed disc; Mars at 2 ms was a dot.
// ---------------------------------------------------------------------------------------------------------------------------------------
namespace {
// the brightest spot of a raw frame and the sky level: the peak is the largest 2x2 minimum (a single hot pixel cannot make it), `rawPeak` the largest single
// value within 4 px of it (for saturation). False when the file cannot be read.
bool planetSpot(const QString& path, double* peak, double* rawPeak, int* px, int* py, double* sky, int* w, int* h)
{
    QFile f(path); if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray d = f.readAll();
    int nx = 0, ny = 0, bitpix = 0; double bzero = 0; qsizetype off = -1;
    for (qsizetype i = 0; i + 80 <= d.size(); i += 80) {
        const QByteArray card = d.mid(i, 80); const QByteArray k = card.left(8).trimmed();
        auto val = [&] { return card.mid(10).split('/').value(0).trimmed().toDouble(); };
        if (k == "NAXIS1") nx = int(val()); else if (k == "NAXIS2") ny = int(val()); else if (k == "BITPIX") bitpix = int(val()); else if (k == "BZERO") bzero = val();
        else if (k == "END") { off = (i / 2880 + 1) * 2880; break; }
    }
    if (off < 0 || bitpix != 16 || nx < 4 || ny < 4 || off + qsizetype(nx) * ny * 2 > d.size()) return false;
    const uchar* b = reinterpret_cast<const uchar*>(d.constData() + off);
    auto at = [&](int x, int y) { const uchar* q = b + (qsizetype(y) * nx + x) * 2; return double(qint16((q[0] << 8) | q[1])) + bzero; };
    double best = -1; int bx = 0, by = 0; std::vector<float> samp;
    for (int y = 0; y + 1 < ny; ++y) for (int x = 0; x + 1 < nx; ++x) {
        const double m = std::min(std::min(at(x, y), at(x + 1, y)), std::min(at(x, y + 1), at(x + 1, y + 1)));
        if (m > best) { best = m; bx = x; by = y; }
        if (((y * nx + x) % 997) == 0) samp.push_back(float(at(x, y)));
    }
    double raw = 0; for (int y = std::max(0, by - 4); y <= std::min(ny - 1, by + 4); ++y) for (int x = std::max(0, bx - 4); x <= std::min(nx - 1, bx + 4); ++x) raw = std::max(raw, at(x, y));
    std::nth_element(samp.begin(), samp.begin() + samp.size() / 2, samp.end());
    *peak = best; *rawPeak = raw; *px = bx; *py = by; *sky = samp[samp.size() / 2]; *w = nx; *h = ny;
    return true;
}
}

bool runActive();
QJsonObject cmdPlanets(const Parsed& p, const Cmd& c)
{
    if (p.v.contains("measure")) {
        double pk, raw, sky; int x, y, w, h;
        if (!planetSpot(str(p, "measure"), &pk, &raw, &x, &y, &sky, &w, &h)) return failure("cannot read " + str(p, "measure") + " (16-bit FITS expected)");
        return {{"ok", true}, {"peak", pk}, {"raw_peak", raw}, {"sky", sky}, {"x", x}, {"y", y}, {"offset_px", QJsonArray{x - w / 2, y - h / 2}}, {"saturated", raw >= 0.95 * 65535}};
    }
    if (!Ephemeris::available()) return failure("SPICE is not active: " + Ephemeris::description());
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone); o.weather.clear();
    if (p.v.contains("names")) { o.planets = str(p, "names").toLower().split(',', Qt::SkipEmptyParts); for (QString& x : o.planets) x = x.trimmed(); }
    if (o.planets.isEmpty()) return failure("no planets asked for");
    const QDateTime t0 = QDateTime::currentDateTimeUtc();
    const QString night = o.date.toString(Qt::ISODate);
    // the order: the window we are in (or the nearer one) gives each planet's time up there; the one that leaves first goes first, and one that is not up
    // yet is waited for when its time comes within --max-minutes. Planets the window does not list follow in the order given, if they are up.
    const QJsonObject tp = Planner::twilightPlanets(o);
    QMap<QString, QDateTime> upFrom; QStringList order;
    for (const char* k : {"dusk", "dawn"}) {
        const QJsonObject w = tp[k].toObject(); if (!w.contains("start")) continue;
        if (t0 < parseZ(w["start"].toString()).addSecs(-3 * 3600) || t0 > parseZ(w["end"].toString()).addSecs(3600)) continue;
        for (const QJsonValue& v : w["planets"].toArray()) { const QString n = v.toObject()["name"].toString(); if (o.planets.contains(n) && !order.contains(n)) { order << n; upFrom[n] = parseZ(v.toObject()["from"].toString()); } }
    }
    for (const QString& n : o.planets) if (!order.contains(n) && n != "sun") order << n;
    const QDateTime deadline = t0.addSecs(qint64(num(p, c, "max-minutes") * 60));
    auto placed = [&](const QString& n, const QDateTime& t, QString* why) {     // 20 deg is goto-body's floor; the window also held the horizon profile
        const QJsonObject b = bodyJson(n, o.site, t);
        if (!b["ok"].toBool()) { *why = "unknown body"; return false; }
        if (b["alt_deg"].toDouble() < 20) { *why = QString("altitude %1 deg").arg(b["alt_deg"].toDouble(), 0, 'f', 0); return false; }
        if (b["elongation_deg"].toDouble() < 10) { *why = "within 10 deg of the Sun"; return false; }
        return true;
    };
    QJsonArray todo, skipped; QStringList pending;
    for (const QString& n : order) {
        QString why;
        if (placed(n, t0, &why)) { todo.append(n); pending << n; }
        else if (upFrom.contains(n) && upFrom[n] > t0 && upFrom[n] < deadline) { todo.append(QString("%1 (from %2 UTC)").arg(n, upFrom[n].toString("HH:mm"))); pending << n; }
        else skipped.append(QJsonObject{{"name", n}, {"why", why}});
    }
    if (p.v.contains("dry-run")) return {{"ok", true}, {"dry_run", true}, {"night", night}, {"shoot", todo}, {"skipped", skipped}, {"twilight_planets", tp}};
    if (pending.isEmpty()) return {{"ok", true}, {"shot", QJsonArray()}, {"skipped", skipped}, {"note", "no planet is up"}};
    if (Astro::altAz(Astro::sunPosition(t0), o.site, t0).alt > -3) return failure("the Sun is barely below the horizon; refusing to slew for planets");
    { QProcess pg; pg.start("pgrep", {"-x", "CelestronOrigin"}); pg.waitForFinished(3000); if (pg.exitCode() == 0) return failure("the GUI app is running; it holds the telescope"); }
    if (!g_planetsInRun && runActive()) return failure("an unattended run is in progress; it holds the telescope (it shoots the planets itself in twilight)");
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) return failure(who);
    if (!initialised()) return failure("the telescope is not initialised (mount not aligned, or TaskController not ready); initialize first");

    // starting exposures at ISO 100 (scaled for another ISO), from the 12 Dec frames and the planets' relative surface brightness
    static const QMap<QString, double> start{{"mercury", 0.002}, {"venus", 0.001}, {"mars", 0.002}, {"jupiter", 0.003}, {"saturn", 0.01}, {"uranus", 0.05}, {"neptune", 0.12}, {"pluto", 2.0}, {"moon", 0.001}};
    static const QMap<QString, double> moons{{"jupiter", 0.4}, {"saturn", 1.5}};
    const int iso = int(num(p, c, "iso")), frames = std::max(1, int(num(p, c, "frames"))), moonFrames = std::max(0, int(num(p, c, "moon-frames")));
    const double isoScale = 100.0 / iso, black = 4985, full = 65535, aim = black + 0.4 * (full - black);
    QJsonArray shot;
    // checked before every exposure: the session's own end, and the run's stop, replan and window end (a frame is at most 4 s, so this answers within seconds)
    auto stopping = [&]() { return QDateTime::currentDateTimeUtc() >= deadline || (g_surveyAbort && g_surveyAbort()); };
    while (!pending.isEmpty()) {
        if (QDateTime::currentDateTimeUtc() >= deadline) { note({{"planets", "out of time; stopping"}}); break; }
        if (g_surveyAbort && g_surveyAbort()) { note({{"planets", "the run needs the telescope; stopping"}}); break; }
        QString n, why;
        for (const QString& k : pending) if (placed(k, QDateTime::currentDateTimeUtc(), &why)) { n = k; break; }
        if (n.isEmpty()) {                                                    // none up now: wait for the next one the window promises, if it comes in time
            QDateTime next; for (const QString& k : pending) if (upFrom.contains(k) && upFrom[k] > QDateTime::currentDateTimeUtc() && (!next.isValid() || upFrom[k] < next)) next = upFrom[k];
            if (!next.isValid() || next >= deadline) { for (const QString& k : pending) skipped.append(QJsonObject{{"name", k}, {"why", "not placed in time"}}); break; }
            note({{"planets", "waiting"}, {"until", next.toString(Qt::ISODate)}, {"for", QJsonArray::fromStringList(pending)}});
            sleepMs(int(std::clamp(QDateTime::currentDateTimeUtc().msecsTo(next), qint64(5000), qint64(30000))));
            for (const QString& k : pending) if (upFrom.contains(k) && upFrom[k] <= QDateTime::currentDateTimeUtc() && !placed(k, QDateTime::currentDateTimeUtc(), &why)) upFrom[k] = upFrom[k].addSecs(120);
            continue;
        }
        pending.removeAll(n);
        QJsonObject r{{"name", n}};
        const QDateTime now = QDateTime::currentDateTimeUtc();
        Astro::BodyView b; Astro::bodyPosition(n, o.site, now, &b);
        const Astro::AltAz aa = Astro::altAz(b.eq, o.site, now);
        if (aa.alt < 20 || Astro::separationDeg(b.eq, Astro::sunPosition(now)) < 10) { r["error"] = "no longer placed (low, or near the Sun)"; shot.append(r); continue; }
        r["alt"] = std::round(aa.alt); r["az"] = std::round(aa.az);
        note({{"planets", "goto"}, {"name", n}, {"alt", r["alt"]}, {"az", r["az"]}});
        const QJsonObject g = call("goto", {{"ra_hours", b.eq.raHours}, {"dec_deg", b.eq.decDeg}, {"timeout", 240}}, 300000);
        if (!g["ok"].toBool()) { r["error"] = "goto failed: " + g["error"].toString(); shot.append(r); note({{"planets", "goto failed"}, {"at", r}}); continue; }
        const QString dir = originDataDir() + "/planets/" + night + "/" + n; QDir().mkpath(dir);
        auto snap = [&](double e, double* pk, double* raw, int* x, int* y, double* sky, int* w, int* h) -> QString {
            const QJsonObject s = call("snapshot", {{"dir", dir}, {"exposure", e}, {"iso", iso}, {"binning", 1}, {"timeout", int(e) + 40}}, (int(e) + 90) * 1000);
            if (!s["ok"].toBool() || !s["path"].toString().endsWith(".fits", Qt::CaseInsensitive)) return QString();
            return planetSpot(s["path"].toString(), pk, raw, x, y, sky, w, h) ? s["path"].toString() : QString();
        };
        // find the exposure: the disc at about 40% of full scale, no pixel saturated; a planet that never stands out is behind cloud or a tree
        double e = start.value(n, 0.01) * isoScale, pk = 0, raw = 0, sky = black; int x = 0, y = 0, w = 1, h = 1; bool found = false;
        QJsonArray tries;
        for (int k = 0; k < 6 && !stopping(); ++k) {
            e = std::clamp(e, 0.001, 4.0);
            const QString f = snap(e, &pk, &raw, &x, &y, &sky, &w, &h);
            if (f.isEmpty()) { tries.append(QJsonObject{{"exposure_s", e}, {"error", "snapshot failed"}}); continue; }
            tries.append(QJsonObject{{"exposure_s", e}, {"peak", std::round(pk)}, {"raw_peak", std::round(raw)}, {"sky", std::round(sky)}, {"x", x}, {"y", y}});
            const double sig = pk - sky;
            if (raw >= 0.95 * full) { if (e <= 0.001) { found = true; break; } e /= 3; continue; }
            if (sig < 400) { e *= 4; continue; }
            found = true;
            // the settled exposure keeps the same 4 s ceiling as the trials: through thin cloud the disc barely clears the sky and the ratio runs away (169 s, 29 Dec)
            const double next = std::clamp(e * (aim - sky) / std::max(sig, 1.0), 0.001, 4.0);
            if (std::abs(std::log(next / e)) < std::log(1.6)) break;
            e = next;
        }
        e = std::clamp(e, 0.001, 4.0);
        r["exposure_tries"] = tries;
        if (stopping()) { r["error"] = "stopped during the exposure search"; shot.append(r); note({{"planets", "stopping"}, {"at", r}}); break; }
        if (!found) { r["error"] = "the planet did not stand out of the sky (cloud, or something in the way)"; shot.append(r); note({{"planets", "not found"}, {"at", r}}); continue; }
        r["exposure_s"] = e; r["iso"] = iso; r["offset_px"] = QJsonArray{x - w / 2, y - h / 2};
        int ok = 0, dithers = 0; double sumPk = 0; const int ditherEvery = std::max(0, int(num(p, c, "dither")));
        // this planet's share of the time left, so the planets still to come are not starved by a long burst on the first
        const QDateTime shareEnd = QDateTime::currentDateTimeUtc().addSecs(QDateTime::currentDateTimeUtc().secsTo(deadline) / (pending.size() + 1));
        for (int k = 0; k < frames; ++k) {
            if (stopping()) break;
            if (!pending.isEmpty() && QDateTime::currentDateTimeUtc() >= shareEnd) { r["cut_short"] = "its share of the window used; the other planets follow"; break; }
            if (ditherEvery > 0 && k > 0 && k % ditherEvery == 0) {
                Astro::BodyView bd; Astro::bodyPosition(n, o.site, QDateTime::currentDateTimeUtc(), &bd);
                const QJsonObject dg = call("goto", {{"ra_hours", bd.eq.raHours}, {"dec_deg", bd.eq.decDeg}, {"timeout", 120}}, 150000);
                if (dg["ok"].toBool()) { ++dithers; sleepMs(1500); }                    // let the mount settle; the sharpness ranking drops a shaken frame anyway
            }
            double fpk, fraw, fsky; int fx, fy, fw, fh;
            if (!snap(e, &fpk, &fraw, &fx, &fy, &fsky, &fw, &fh).isEmpty()) { ++ok; sumPk += fpk; sky = fsky; }
        }
        r["frames"] = ok; r["dithers"] = dithers; if (ok) r["mean_peak"] = std::round(sumPk / ok);
        if (moons.contains(n) && moonFrames > 0) {
            // the moons are stars of mag 5-9 next to an overexposed disc; keep the twilight sky under ~20,000 ADU above black
            const double skyRate = std::max(1.0, (sky - black) / e);
            const double me = std::clamp(std::min(moons[n] * isoScale, 20000 / skyRate), e, 4.0);
            int mk = 0; for (int k = 0; k < moonFrames && !stopping(); ++k) { double a1, a2, a3; int b1, b2, b3, b4; if (!snap(me, &a1, &a2, &b1, &b2, &a3, &b3, &b4).isEmpty()) ++mk; }
            r["moon_frames"] = mk; r["moon_exposure_s"] = me;
        }
        r["dir"] = dir;
        shot.append(r); note({{"planets", "done"}, {"at", r}});
    }
    QJsonObject res{{"ok", true}, {"night", night}, {"shot", shot}, {"skipped", skipped}};
    QFile lf(originDataDir() + "/planets/planets_" + QString(night).remove('-') + ".jsonl");
    if (lf.open(QIODevice::Append)) lf.write(QJsonDocument(QJsonObject{{"utc", t0.toString(Qt::ISODate)}, {"result", res}}).toJson(QJsonDocument::Compact) + "\n");
    return res;
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// track: follow an asteroid or comet with frames. The telescope tracks the stars; the object drifts across the field at its own rate, so the telescope
// is re-pointed (a goto to the object's position now) whenever it has moved --recentre of the field's short side (50') from the last pointing.
// Each frame is logged with the object's predicted position at mid-exposure and its motion (DATA/track_<name>_<YYYYMMDD>.jsonl), for tools/track_check.py.
// Positions: CSPICE with the object's SPK (tools/fetch_spk.py), astrometric J2000, topocentric. Written for a rehearsal of (99942) Apophis, April 2029.
// ---------------------------------------------------------------------------------------------------------------------------------------
namespace {
QString fitsCard(const QString& file, const QString& key)                 // a header value as text ('' when absent): DATE-OBS, EXPTIME
{
    QFile f(file); if (!f.open(QIODevice::ReadOnly)) return QString();
    for (int block = 0; block < 10; ++block) {
        const QByteArray b = f.read(2880); if (b.size() < 2880) break;
        for (int i = 0; i < 2880; i += 80) {
            const QString card = QString::fromLatin1(b.mid(i, 80)), k = card.left(8).trimmed();
            if (k == "END") return QString();
            if (k == key && card.mid(8, 2) == "= ") return card.mid(10).section('/', 0, 0).trimmed().remove('\'');
        }
    }
    return QString();
}
}

bool runActive();
QJsonObject cmdMosaic(const Parsed& p, const Cmd& c);
QJsonObject cmdTrack(const Parsed& p, const Cmd& c)
{
    if (!Ephemeris::available()) return failure("SPICE is not active: " + Ephemeris::description());
    const QStringList known = loadSpkBodies();
    const QString name = str(p, "name").toLower();
    const Astro::Site site{num(p, c, "lat"), num(p, c, "lon")};
    const double minAlt = num(p, c, "min-alt"), frac = num(p, c, "recentre"), exposure = num(p, c, "exposure"), hours = num(p, c, "hours");
    const int iso = int(num(p, c, "iso"));
    const double fieldShortDeg = 0.84, recentreDeg = std::clamp(frac, 0.05, 0.45) * fieldShortDeg;
    auto where = [&](const QDateTime& t, Astro::BodyView* b) { return Astro::bodyPosition(name, site, t, b); };
    QDateTime now = QDateTime::currentDateTimeUtc();
    Astro::BodyView b;
    if (!where(now, &b)) return failure("unknown object " + name + (known.isEmpty() ? QString(" (fetch its SPK first: tools/fetch_spk.py)") : " (loaded: " + known.join(", ") + ")"));
    auto rateArcsecPerS = [&](const QDateTime& t, double* dRa, double* dDec) {                  // sky motion: RA*cos(Dec) and Dec, arcsec per second
        Astro::BodyView a, z; where(t.addSecs(-30), &a); where(t.addSecs(30), &z);
        double dra = (z.eq.raHours - a.eq.raHours) * 15.0; if (dra > 180) dra -= 360; if (dra < -180) dra += 360;
        *dRa = dra * std::cos(b.eq.decDeg * M_PI / 180.0) * 3600.0 / 60.0; *dDec = (z.eq.decDeg - a.eq.decDeg) * 3600.0 / 60.0;
        return std::hypot(*dRa, *dDec);
    };
    const QDateTime until = now.addSecs(qint64(hours * 3600));
    double dRa = 0, dDec = 0; const double rate = rateArcsecPerS(now, &dRa, &dDec);
    const double trailPx = rate * exposure / 1.48;
    if (p.v.contains("dry-run")) {
        QJsonArray rows; QDateTime aimT = now; Astro::BodyView aim = b; QJsonArray recentres;
        for (QDateTime t = now; t <= until; t = t.addSecs(60)) {
            Astro::BodyView x; where(t, &x); const Astro::AltAz aa = Astro::altAz(x.eq, site, t);
            if (Astro::separationDeg(x.eq, aim.eq) > recentreDeg) { aim = x; aimT = t; recentres.append(t.toString(Qt::ISODate)); }
            if (t.secsTo(now) % 600 == 0) rows.append(QJsonObject{{"utc", t.toString(Qt::ISODate)}, {"ra_hours", x.eq.raHours}, {"dec_deg", x.eq.decDeg}, {"alt_deg", std::round(aa.alt * 10) / 10}, {"az_deg", std::round(aa.az)}});
        }
        return {{"ok", true}, {"dry_run", true}, {"object", name}, {"rate_arcsec_per_min", std::round(rate * 600) / 10}, {"trail_px_per_frame", std::round(trailPx * 10) / 10},
                {"recentre_after_deg", recentreDeg}, {"recentres", recentres}, {"track", rows}};
    }
    { const QString early = tooEarlyToSlew(str(p, "not-before", "dusk"), site); if (!early.isEmpty()) return failure("too early: " + early + "; refusing to slew"); }
    const bool insideRun = p.v.contains("inside-run");                           // called by the run for an extra: the run holds the telescope and reports for us
    if (!insideRun && runActive()) return failure("an unattended run is in progress (run_state.json): stop it first (tools/run_control.py stop), or slot the session in with 'extras add'");
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (!initialised()) return failure("the telescope is not initialised (IsAligned and IsReady): run autorun or initialize first");
    if (call("sequence", {{"action", "status"}}, 10000)["status"].toObject()["active"].toBool()) return failure("a sequence is running");
    { const Astro::AltAz aa = Astro::altAz(b.eq, site, now); if (aa.alt < minAlt) return failure(QString("%1 is at altitude %2 deg, under --min-alt %3").arg(name).arg(aa.alt, 0, 'f', 1).arg(minAlt)); }
    if (trailPx > 3) note({{"warning", QString("the object moves %1 px in a %2 s frame: it will trail; consider a shorter --exposure").arg(trailPx, 0, 'f', 1).arg(exposure)}});

    const QString safe = QString(name).replace(QRegularExpression("[^a-z0-9]+"), "_");
    const QString logPath = originDataDir() + "/track_" + safe + "_" + QDateTime::currentDateTimeUtc().addSecs(-12 * 3600).date().toString("yyyyMMdd") + ".jsonl";   // by Julian day, as the frame log
    QFile logf(logPath); if (!logf.open(QIODevice::Append)) return failure("cannot write " + logPath);
    auto log = [&](const QString& what, QJsonObject o) { o["event"] = what; o["time"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs); logf.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n"); logf.flush(); note(o); };
    auto state = [&](const QString& phase) {
        if (insideRun) { g_run.current = QJsonObject{{"key", name}, {"name", name}, {"tracking", true}, {"until", until.toString(Qt::ISODate)}}; writeRunState(); return; }
        const QJsonObject blk{{"key", name}, {"name", name}, {"start", now.toString(Qt::ISODate)}, {"end", until.toString(Qt::ISODate)}, {"ra_hours", b.eq.raHours}, {"dec_deg", b.eq.decDeg},
                              {"minutes", int(hours * 60)}, {"priority", 0}};
        const QJsonObject st{{"pid", double(QCoreApplication::applicationPid())}, {"night", Planner::currentNightDate("Europe/London").toString(Qt::ISODate)}, {"phase", phase},
                             {"updated", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"current", QJsonObject{{"key", name}, {"name", name}, {"tracking", true}}}, {"block", 0},
                             {"plan", QJsonArray{blk}}, {"log", logPath}};
        QSaveFile f(originDataDir() + "/run_state.json"); if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(st).toJson()); f.commit(); }
    };
    state("tracking");
    const QString stackName = "track " + name + " " + QDateTime::currentDateTime().toString("yyyyMMdd");
    call("monitor", {{"lat_deg", site.latDeg}, {"lon_deg", site.lonDeg}, {"auto_stack", !p.v.contains("no-stack")}});
    Astro::BodyView aim = b; QDateTime aimT;
    auto point = [&](const QString& why) {
        now = QDateTime::currentDateTimeUtc(); where(now.addSecs(20), &aim);            // aim where it will be when the goto has settled
        call("target", {{"name", stackName}, {"ra_hours", aim.eq.raHours}, {"dec_deg", aim.eq.decDeg}});
        const QJsonObject g = call("goto", {{"ra_hours", aim.eq.raHours}, {"dec_deg", aim.eq.decDeg}, {"timeout", 240}}, 300000);
        waitIdle(180); aimT = QDateTime::currentDateTimeUtc();
        log("point", {{"why", why}, {"ok", g["ok"]}, {"error", g["error"]}, {"ra_hours", aim.eq.raHours}, {"dec_deg", aim.eq.decDeg}, {"mount", call("mount_status", {{"fresh", true}}, 15000)["mount"]}});
        return g["ok"].toBool();
    };
    auto startSequence = [&]() {
        const QJsonObject r = call("sequence", {{"action", "start"}, {"exposure", exposure}, {"iso", iso}, {"pipeline", true}, {"focus_pause", true}, {"focus_tweak", false}, {"auto_exposure", false}, {"lat_deg", site.latDeg}});
        return r["ok"].toBool() && r["status"].toObject()["active"].toBool();
    };
    log("track_start", {{"object", name}, {"until", until.toString(Qt::ISODate)}, {"exposure_s", exposure}, {"iso", iso}, {"rate_arcsec_per_min", rate * 60}, {"recentre_after_deg", recentreDeg},
                        {"ephemeris", Ephemeris::description()}});
    if (!point("start")) { state("finished"); return failure("the first goto failed; see " + logPath); }
    call("set", {{"exposure", 0.5}, {"iso", iso}});
    // --firmware: hand the mount the object's path (Mount/TrackMovingTarget with TargetTrack points, the schema of the Celestron app's imaging request) and let
    // it follow; re-pointing then only happens if the firmware does not take it up (IsTrackingMovingTarget stays false)
    // Two shapes of path: "app" (default) is what the Celestron app puts in an imaging job for a planet, the Moon, an asteroid or a comet: 16 points one second
    // apart, 30-45 s ahead (decoded from the iOS app, 2026-10-31), so the firmware presumably takes a rate from them; it is re-sent every --refresh minutes so a
    // changing rate (Apophis) is followed. "long" covers the whole session, a point every --track-step minutes (what was tried first, 2026-10-31: also followed).
    bool firmware = false; QDateTime lastSent;
    const bool appStyle = str(p, "track-style", "app") != "long";
    auto sendTrack = [&](const QString& why) {
        QJsonArray track; const QDateTime t0 = QDateTime::currentDateTimeUtc();
        if (appStyle) for (int k = 0; k < 16; ++k) { const QDateTime t = t0.addSecs(30 + k); Astro::BodyView x; where(t, &x); track.append(QJsonObject{{"ra_hours", x.eq.raHours}, {"dec_deg", x.eq.decDeg}, {"jd", Astro::julianDate(t)}}); }
        else {
            const int stepS = std::max(10, int(num(p, c, "track-step") * 60));
            for (QDateTime t = t0.addSecs(-120); t <= until.addSecs(600); t = t.addSecs(stepS)) { Astro::BodyView x; where(t, &x); track.append(QJsonObject{{"ra_hours", x.eq.raHours}, {"dec_deg", x.eq.decDeg}, {"jd", Astro::julianDate(t)}}); }
        }
        const QJsonObject r = call("track_moving", {{"track", track}}, 20000);
        lastSent = t0;
        sleepMs(5000);
        const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
        firmware = ms["IsTrackingMovingTarget"].toBool();
        log("firmware_track", {{"why", why}, {"style", appStyle ? "app" : "long"}, {"sent", r["ok"]}, {"points", track.size()}, {"ack", r["ack"]}, {"error", r["error"]},
                               {"is_tracking_moving_target", firmware}, {"mount", ms}});
    };
    if (p.v.contains("firmware")) sendTrack("start");
    if (!startSequence()) { state("finished"); return failure("the sequence would not start"); }
    QString endWhy; int frames = 0, recentres = 0, restarts = 0; QString lastFile;
    while (endWhy.isEmpty()) {
        sleepMs(10000); now = QDateTime::currentDateTimeUtc(); state("tracking");
        Control k; if (takeControl(&k) && k.action == "stop") { endWhy = "stop requested"; if (insideRun) g_run.stop = true; break; }
        if (now >= until) { endWhy = "time"; break; }
        if (Astro::altAz(Astro::sunPosition(now), site, now).alt > -12) { endWhy = "dawn"; break; }
        where(now, &b);
        if (Astro::altAz(b.eq, site, now).alt < minAlt) { endWhy = "below --min-alt"; break; }
        const QJsonObject st = call("sequence", {{"action", "status"}}, 20000)["status"].toObject();
        const QString file = st["last"].toObject()["file"].toString();
        if (!file.isEmpty() && file != lastFile) {
            lastFile = file; ++frames;
            // the frame's time: DATE-OBS, taken as the start of the exposure (tools/track_check.py fits the offset if not); the motion lets it shift the prediction
            const QString dobs = fitsCard(file, "DATE-OBS"); const double ex = fitsCard(file, "EXPTIME").toDouble();
            QDateTime t0 = QDateTime::fromString(dobs, Qt::ISODate); t0.setTimeZone(QTimeZone::utc());
            const QDateTime mid = t0.isValid() ? t0.addMSecs(qint64(ex * 500)) : now;
            Astro::BodyView m; where(mid, &m); double vr = 0, vd = 0; rateArcsecPerS(mid, &vr, &vd);
            const QJsonObject last = st["last"].toObject();
            log("frame", {{"file", file}, {"date_obs", dobs}, {"exptime", ex}, {"mid_utc", mid.toString(Qt::ISODateWithMs)}, {"ra_hours", m.eq.raHours}, {"dec_deg", m.eq.decDeg},
                          {"rate_ra_arcsec_s", vr}, {"rate_dec_arcsec_s", vd}, {"verdict", last["verdict"]}, {"stars", last["stars"]},
                          {"offset_from_aim_arcmin", Astro::separationDeg(m.eq, aim.eq) * 60}});
        }
        if (!st["active"].toBool()) {
            if (++restarts > 5) { endWhy = "the sequence kept stopping"; break; }
            log("sequence_restart", {{"reason", st["stop_reason"]}}); startSequence(); continue;
        }
        if (firmware) {                                                                   // the mount should be following: compare its position with the object's
            const QJsonObject ms = call("mount_status", {}, 15000)["mount"].toObject();
            const Astro::Equatorial mp{ms["Ra"].toDouble() * 12.0 / M_PI, ms["Dec"].toDouble() * 180.0 / M_PI};
            const double off = Astro::separationDeg(mp, b.eq) * 60;
            if (!ms["IsTrackingMovingTarget"].toBool()) { firmware = false; log("firmware_track_lost", {{"mount_offset_arcmin", off}}); }
            else if (frames % 6 == 0) log("firmware_follow", {{"mount_offset_arcmin", off}, {"from_aim_arcmin", Astro::separationDeg(b.eq, aim.eq) * 60},
                                                             {"alt_deg", ms["Alt"].toDouble() * 180 / M_PI}, {"az_deg", ms["Azm"].toDouble() * 180 / M_PI}});
            if (firmware && appStyle && lastSent.secsTo(now) >= num(p, c, "refresh") * 60) sendTrack("refresh");
            if (firmware) continue;
        }
        if (Astro::separationDeg(b.eq, aim.eq) > recentreDeg) {
            call("sequence", {{"action", "stop"}, {"reason", "re-pointing at the moving object"}});
            ++recentres; if (!point(QString("drifted %1' from the last pointing").arg(Astro::separationDeg(b.eq, aim.eq) * 60, 0, 'f', 1))) { endWhy = "a goto failed"; break; }
            startSequence();
        }
    }
    call("sequence", {{"action", "stop"}, {"reason", "track end: " + endWhy}});
    const QJsonObject sk = call("stack", {}, 60000);
    log("track_end", {{"why", endWhy}, {"frames", frames}, {"recentres", recentres}, {"restarts", restarts}, {"stack", sk["stack"]}});
    state("finished");
    return {{"ok", true}, {"object", name}, {"why", endWhy}, {"frames", frames}, {"recentres", recentres}, {"log", logPath}};
}

// mosaic: an area bigger than the field, as a grid of pointings visited in turn. Field rotation turns the frame on the sky through the night, so the grid step is the
// square that stays inside the 0.84 x 1.25 deg field at any angle (0.84/sqrt 2): every grid cell is covered on every visit whatever the rotation, and the frames
// overlap generously, which tools/canvas_stack.py (each frame through its own plate solution onto one canvas) turns into depth rather than seams.
// Short visits in turn rather than one long block per pointing: each pointing collects frames across the whole session's sky (twilight, Moon, haze), so the
// joins do not show steps in level, and a cloudy spell costs every pointing a little rather than one pointing all.
QJsonObject cmdMosaic(const Parsed& p, const Cmd& c)
{
    if (!p.v.contains("ra-hours") || !p.v.contains("dec-deg")) return failure("--ra-hours and --dec-deg (the centre) are needed");
    const QString name = str(p, "name", "mosaic");
    const Astro::Site site{num(p, c, "lat"), num(p, c, "lon")};
    const double ra0 = num(p, c, "ra-hours") * 15.0 * M_PI / 180.0, dec0 = num(p, c, "dec-deg") * M_PI / 180.0;
    const double W = num(p, c, "width"), H = num(p, c, "height"), step = std::max(0.1, num(p, c, "step")), visitMin = std::max(1.0, num(p, c, "visit"));
    const double hours = num(p, c, "hours"), maxExp = num(p, c, "max-exposure"), minAlt = num(p, c, "min-alt"); const int iso = int(num(p, c, "iso"));
    const int nx = std::max(1, int(std::ceil(W / step - 1e-6))), ny = std::max(1, int(std::ceil(H / step - 1e-6)));
    struct Tile { int i, j; Astro::Equatorial eq; };
    QList<Tile> tiles;
    for (int j = 0; j < ny; ++j)
        for (int k = 0; k < nx; ++k) {
            const int i = (j % 2 == 0) ? k : nx - 1 - k;                                // serpentine: neighbours follow each other
            // tangent-plane offsets (xi east, eta north) of the cell centre, back to RA/Dec (inverse gnomonic)
            const double xi = ((i + 0.5) * step - nx * step / 2) * M_PI / 180.0, eta = ((j + 0.5) * step - ny * step / 2) * M_PI / 180.0;
            const double den = std::cos(dec0) - eta * std::sin(dec0);
            const double ra = ra0 + std::atan2(xi, den), dec = std::atan2(std::sin(dec0) + eta * std::cos(dec0), std::hypot(xi, den));
            tiles.append({i, j, {std::fmod(ra * 180.0 / M_PI / 15.0 + 24.0, 24.0), dec * 180.0 / M_PI}});
        }
    QDateTime now = QDateTime::currentDateTimeUtc();
    const QDateTime until = now.addSecs(qint64(hours * 3600));
    auto tileJson = [&](const Tile& t) {
        const Astro::AltAz aa = Astro::altAz(t.eq, site, now); const Planner::RotLimit r = Planner::maxExposure(t.eq.raHours, t.eq.decDeg, site, now, 2.0);
        return QJsonObject{{"tile", QString("%1,%2").arg(t.i).arg(t.j)}, {"ra_hours", t.eq.raHours}, {"dec_deg", t.eq.decDeg}, {"alt_deg", std::round(aa.alt * 10) / 10}, {"az_deg", std::round(aa.az)},
                           {"exposure_limit_s", std::isfinite(r.tMax) ? QJsonValue(std::round(r.tMax * 10) / 10) : QJsonValue()}};
    };
    const double cycleMin = tiles.size() * (visitMin + 0.75);                              // ~45 s per goto and settle
    if (p.v.contains("dry-run")) {
        QJsonArray ts; for (const Tile& t : tiles) ts.append(tileJson(t));
        return {{"ok", true}, {"dry_run", true}, {"name", name}, {"grid", QString("%1 x %2").arg(nx).arg(ny)}, {"step_deg", step}, {"covers_deg", QString("%1 x %2").arg(nx * step, 0, 'f', 2).arg(ny * step, 0, 'f', 2)},
                {"round_minutes", std::round(cycleMin)}, {"rounds", std::round(hours * 60 / cycleMin * 10) / 10}, {"tiles", ts}};
    }
    { const QString early = tooEarlyToSlew(str(p, "not-before", "dusk"), site); if (!early.isEmpty()) return failure("too early: " + early + "; refusing to slew"); }
    const bool insideRun = p.v.contains("inside-run");
    if (!insideRun && runActive()) return failure("an unattended run is in progress (run_state.json): stop it first (tools/run_control.py stop), or slot the session in with 'extras add --kind mosaic'");
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (!initialised()) return failure("the telescope is not initialised (IsAligned and IsReady): run autorun or initialize first");
    if (call("sequence", {{"action", "status"}}, 10000)["status"].toObject()["active"].toBool()) return failure("a sequence is running");

    const QString safe = QString(name).toLower().replace(QRegularExpression("[^a-z0-9]+"), "_");
    // named by the night (the evening's date), not the calendar day: a session that stands aside before midnight carries on after it from the same log
    const QString logPath = originDataDir() + "/mosaic_" + safe + "_" + Planner::currentNightDate("Europe/London").toString("yyyyMMdd") + ".jsonl";
    QFile logf(logPath); if (!logf.open(QIODevice::Append)) return failure("cannot write " + logPath);
    auto log = [&](const QString& what, QJsonObject o) { o["event"] = what; o["time"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs); logf.write(QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n"); logf.flush(); note(o); };
    auto state = [&](const QString& phase, const QJsonObject& cur) {
        if (insideRun) { g_run.current = cur; writeRunState(); return; }
        const QJsonObject blk{{"key", name}, {"name", name}, {"start", now.toString(Qt::ISODate)}, {"end", until.toString(Qt::ISODate)}, {"ra_hours", num(p, c, "ra-hours")}, {"dec_deg", num(p, c, "dec-deg")},
                              {"minutes", int(hours * 60)}, {"priority", 0}};
        const QJsonObject st{{"pid", double(QCoreApplication::applicationPid())}, {"night", Planner::currentNightDate("Europe/London").toString(Qt::ISODate)}, {"phase", phase},
                             {"updated", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"current", cur}, {"block", 0}, {"plan", QJsonArray{blk}}, {"log", logPath}};
        QSaveFile f(originDataDir() + "/run_state.json"); if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(st).toJson()); f.commit(); }
    };
    { QJsonArray ts; for (const Tile& t : tiles) ts.append(tileJson(t));
      log("mosaic_start", {{"name", name}, {"centre_ra_hours", num(p, c, "ra-hours")}, {"centre_dec_deg", num(p, c, "dec-deg")}, {"width_deg", W}, {"height_deg", H}, {"step_deg", step},
                           {"grid", QString("%1 x %2").arg(nx).arg(ny)}, {"visit_min", visitMin}, {"until", until.toString(Qt::ISODate)}, {"iso", iso}, {"tiles", ts}}); }
    call("monitor", {{"lat_deg", site.latDeg}, {"lon_deg", site.lonDeg}, {"auto_stack", false}});      // frames analysed (verdicts), not live-stacked: canvas_stack.py builds the picture
    QString endWhy; int frames = 0, visits = 0, round = 0, cloudyVisits = 0; QString lastFile; QMap<QString, int> perTile;
    // a session that stood aside for cloud (or was restarted) carries on after the last pointing it visited tonight, not from the first
    { QFile prev(logPath); QString lastTile;
      if (prev.open(QIODevice::ReadOnly)) for (const QByteArray& l : prev.readAll().split('\n')) { const QJsonObject j = QJsonDocument::fromJson(l).object(); if (j["event"].toString() == "visit") lastTile = j["tile"].toString(); }
      for (int k = 0; k < tiles.size(); ++k) if (QString("%1,%2").arg(tiles[k].i).arg(tiles[k].j) == lastTile) { for (int r = 0; r <= k; ++r) tiles.append(tiles.takeFirst()); break; } }
    auto stopSeq = [&](const QString& why) { call("sequence", {{"action", "stop"}, {"reason", why}}); sleepMs(2000); };
    while (endWhy.isEmpty()) {
        ++round; int visitedThisRound = 0;
        for (const Tile& t : tiles) {
            now = QDateTime::currentDateTimeUtc();
            if (now >= until) { endWhy = "time"; break; }
            if (Astro::altAz(Astro::sunPosition(now), site, now).alt > -12) { endWhy = "dawn"; break; }
            if (insideRun && rainSoon()) { endWhy = "rain forecast"; g_run.rain = true; break; }
            const QString tid = QString("%1,%2").arg(t.i).arg(t.j);
            const Astro::AltAz aa = Astro::altAz(t.eq, site, now);
            if (aa.alt < minAlt) { log("skip", {{"tile", tid}, {"why", QString("altitude %1").arg(aa.alt, 0, 'f', 1)}}); continue; }
            const QString key = name + " " + tid;
            const QJsonObject cur{{"key", key}, {"name", name + " tile " + tid}, {"mosaic", true}, {"ra_hours", t.eq.raHours}, {"dec_deg", t.eq.decDeg}, {"until", until.toString(Qt::ISODate)}};
            state("mosaic", cur);
            call("target", {{"name", key}, {"ra_hours", t.eq.raHours}, {"dec_deg", t.eq.decDeg}});
            const QJsonObject g = call("goto", {{"ra_hours", t.eq.raHours}, {"dec_deg", t.eq.decDeg}, {"timeout", 240}}, 300000);
            waitIdle(180);
            const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
            log("visit", {{"tile", tid}, {"round", round}, {"ok", g["ok"]}, {"error", g["error"]}, {"ra_hours", t.eq.raHours}, {"dec_deg", t.eq.decDeg}, {"alt_deg", aa.alt}, {"az_deg", aa.az},
                          {"mount_ra_hours", ms["Ra"].toDouble() * 12.0 / M_PI}, {"mount_dec_deg", ms["Dec"].toDouble() * 180.0 / M_PI}});
            if (!g["ok"].toBool()) { if (++visits > 3 && frames == 0) { endWhy = "gotos fail"; break; } continue; }
            ++visits; ++visitedThisRound;
            const Planner::RotLimit rl = Planner::maxExposure(t.eq.raHours, t.eq.decDeg, site, now, 2.0);
            const double expo = std::max(1.0, std::floor(std::min(maxExp, std::isfinite(rl.tMax) ? rl.tMax : maxExp)));
            const QDateTime visitEnd = std::min(until, QDateTime::currentDateTimeUtc().addSecs(qint64(visitMin * 60)));
            const QJsonObject sr = call("sequence", {{"action", "start"}, {"exposure", expo}, {"iso", iso}, {"pipeline", true}, {"focus_pause", true}, {"auto_exposure", true},
                                                     {"min_exposure", 1.0}, {"max_exposure", std::max(maxExp, expo)}, {"lat_deg", site.latDeg}});
            if (!(sr["ok"].toBool() && sr["status"].toObject()["active"].toBool())) { log("sequence_refused", {{"tile", tid}, {"error", sr["error"]}}); continue; }
            int visitFrames = 0, visitGood = 0;
            while (QDateTime::currentDateTimeUtc() < visitEnd) {
                sleepMs(5000);
                Control k; if (takeControl(&k) && k.action == "stop") { endWhy = "stop requested"; if (insideRun) g_run.stop = true; break; }
                const QJsonObject st = call("sequence", {{"action", "status"}}, 20000)["status"].toObject();
                const QJsonObject last = st["last"].toObject(); const QString file = last["file"].toString();
                if (!file.isEmpty() && file != lastFile) {
                    lastFile = file; ++frames; ++perTile[tid]; ++visitFrames; if (last["stars"].toInt() >= 30) ++visitGood;
                    log("frame", {{"file", file}, {"tile", tid}, {"round", round}, {"exptime", fitsCard(file, "EXPTIME").toDouble()}, {"date_obs", fitsCard(file, "DATE-OBS")},
                                  {"verdict", last["verdict"]}, {"stars", last["stars"]}, {"hfr_px", last["hfr_px"]}});
                }
                if (!st["active"].toBool()) { log("sequence_stopped", {{"tile", tid}, {"reason", st["stop_reason"]}}); break; }
            }
            stopSeq("mosaic: next pointing");
            // the frame in flight when the sequence stopped belongs to this pointing too
            const QJsonObject st = call("sequence", {{"action", "status"}}, 20000)["status"].toObject(); const QString file = st["last"].toObject()["file"].toString();
            if (!file.isEmpty() && file != lastFile) { lastFile = file; ++frames; ++perTile[tid];
                log("frame", {{"file", file}, {"tile", tid}, {"round", round}, {"exptime", fitsCard(file, "EXPTIME").toDouble()}, {"date_obs", fitsCard(file, "DATE-OBS")},
                              {"verdict", st["last"].toObject()["verdict"]}, {"stars", st["last"].toObject()["stars"]}}); }
            if (!endWhy.isEmpty()) break;
            // cloud: a visit whose frames mostly show under 30 stars (clear frames here show 50-130). Two such visits running and the session stands aside, so the run can
            // look for clear sky elsewhere with its own cloud handling; the run offers the session again later (runExtra: retry after 20 min)
            if (visitFrames >= 2 && visitGood * 2 < visitFrames) { if (++cloudyVisits >= 2) { endWhy = "cloudy"; log("cloudy", {{"tile", tid}, {"good", visitGood}, {"frames", visitFrames}}); break; } }
            else if (visitFrames >= 2) cloudyVisits = 0;
        }
        if (endWhy.isEmpty() && visitedThisRound == 0) endWhy = "no pointing is above --min-alt";
    }
    stopSeq("mosaic end: " + endWhy);
    QJsonObject pt; for (auto it = perTile.begin(); it != perTile.end(); ++it) pt[it.key()] = it.value();
    log("mosaic_end", {{"why", endWhy}, {"rounds", round}, {"visits", visits}, {"frames", frames}, {"frames_per_tile", pt}});
    state("finished", QJsonObject{{"key", name}, {"name", name}});
    return {{"ok", true}, {"name", name}, {"why", endWhy}, {"rounds", round}, {"visits", visits}, {"frames", frames}, {"frames_per_tile", pt}, {"log", logPath}};
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// extras: sessions slotted into a night by hand. ~/.config/origin/extras.json is a list of
//   {"id", "night": "YYYY-MM-DD" (the evening's date), "start": "HH:MM" local or "dark" (Sun below -12), "end": "HH:MM" local, "kind": "track", "object", "options": {...}}
// The unattended run starts each one when it falls due (between blocks or in the middle of one, which it resumes afterwards) and records it in
// DATA/extras_done.json so it runs once. Nothing has to be stopped or scheduled elsewhere; if the night is cloudy the session simply waits until "end".
// ---------------------------------------------------------------------------------------------------------------------------------------
QString extrasPath() { return QDir::homePath() + "/.config/origin/extras.json"; }

QMap<QString, QDateTime> g_extraCooldown;                                         // extras that stood aside (a mosaic under cloud): not offered again before this
QJsonObject dueExtra(const QDateTime& now)
{
    QFile f(extrasPath()); if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonArray list = QJsonDocument::fromJson(f.readAll()).array();
    const QJsonObject done = readJsonFile(originDataDir() + "/extras_done.json");
    const QDateTime loc = now.toTimeZone(g_run.zone.isValid() ? g_run.zone : QTimeZone::systemTimeZone());
    auto at = [&](const QString& hm) {                                              // HH:MM on the evening of the night (after midnight: the next day)
        const QTime t = QTime::fromString(hm, "HH:mm"); if (!t.isValid()) return QDateTime();
        QDate d = QDate::fromString(g_run.night, Qt::ISODate); if (t.hour() < 12) d = d.addDays(1);
        return QDateTime(d, t, loc.timeZone());
    };
    for (const QJsonValue& v : list) {
        const QJsonObject e = v.toObject();
        if (e["night"].toString() != g_run.night || done.contains(e["id"].toString())) continue;
        if (g_extraCooldown.contains(e["id"].toString()) && now < g_extraCooldown[e["id"].toString()]) continue;
        const QDateTime end = at(e["end"].toString());
        if (!end.isValid() || now >= end) continue;
        const QString st = e["start"].toString("dark");
        if (st == "dark") { if (!tooEarlyToSlew("dusk", g_run.o.site).isEmpty()) continue; }
        else { const QDateTime s0 = at(st); if (!s0.isValid() || now < s0) continue; }
        return e;
    }
    return {};
}

// Large targets for mosaics, as areas on the sky (centre J2000, extent east-west x north-south in deg; my estimates of the full nebulae, not catalogue sizes).
// A mosaic extra with "alternatives": "auto" may switch to one of these when its own area is under cloud and the all-sky camera shows this one clear.
struct MosaicArea { const char* name; double raHours, decDeg, w, h; };
const QList<MosaicArea>& mosaicAreas()
{
    static const QList<MosaicArea> a = {
        {"IC 1805 Heart", 2.524, 61.48, 2.1, 1.6}, {"IC 1848 Soul", 2.883, 60.43, 2.0, 1.3}, {"NGC 1499 California", 4.0, 36.42, 2.6, 1.0},
        {"NGC 7000 North America and Pelican", 20.93, 44.2, 2.4, 2.0}, {"IC 1396 Elephant Trunk", 21.65, 57.5, 2.8, 2.8}, {"M31 Andromeda", 0.712, 41.27, 3.0, 1.8},
        {"Veil complex", 20.85, 31.0, 3.4, 3.0}, {"M45 Pleiades", 3.79, 24.12, 2.0, 2.0}};
    return a;
}
// the share of all-sky catalogue stars within radiusDeg of (alt, az) that were seen; -1 when fewer than 4 were tested there
double clearNear(const QJsonObject& sky, double alt, double az, double radiusDeg = 25)
{
    int n = 0, seen = 0;
    for (const QJsonValue& v : sky["stars"].toArray()) {
        const QJsonArray a = v.toArray(); const double sa = a[0].toDouble() * M_PI / 180, sz = a[1].toDouble() * M_PI / 180, ta = alt * M_PI / 180, tz = az * M_PI / 180;
        const double sep = std::acos(std::clamp(std::sin(sa) * std::sin(ta) + std::cos(sa) * std::cos(ta) * std::cos(sz - tz), -1.0, 1.0)) * 180 / M_PI;
        if (sep <= radiusDeg) { ++n; seen += a[2].toInt(); }
    }
    return n >= 4 ? double(seen) / n : -1;
}
// The all-sky camera is at the IoA, 2.05 km from the telescope at bearing 293 deg. Low cloud is close: at a 1 km base, cloud 45 deg up is only 1 km away, so the
// camera looking the same way sees a different patch. This turns the telescope's direction into the camera's for cloud at `baseKm`: where the line of sight meets the
// cloud layer, seen from the camera.
void toCameraView(double alt, double az, double baseKm, double* altC, double* azC)
{
    const double a = std::max(alt, 5.0) * M_PI / 180, z = az * M_PI / 180, r = baseKm / std::tan(a);
    const double camE = 2.05 * std::sin(293 * M_PI / 180), camN = 2.05 * std::cos(293 * M_PI / 180);
    const double qe = r * std::sin(z) - camE, qn = r * std::cos(z) - camN;
    *altC = std::atan2(baseKm, std::hypot(qe, qn)) * 180 / M_PI; *azC = std::fmod(std::atan2(qe, qn) * 180 / M_PI + 360, 360);
}
// the lowest reported cloud base of the latest METARs (scattered or more), km; 1.5 when none is reported
double cloudBaseKm()
{
    QFile f(originDataDir() + "/metar_history.jsonl"); if (!f.open(QIODevice::ReadOnly)) return 1.5;
    QByteArray last; for (const QByteArray& l : f.readAll().split('\n')) if (!l.trimmed().isEmpty()) last = l;
    double ft = 0;
    for (const QJsonValue& rv : QJsonDocument::fromJson(last).object()["reports"].toArray())
        for (const QJsonValue& cv : rv.toObject()["clouds"].toArray()) { const QJsonObject c = cv.toObject(); const QString cov = c["cover"].toString();
            if ((cov == "SCT" || cov == "BKN" || cov == "OVC") && c["base"].toDouble() > 0 && (ft == 0 || c["base"].toDouble() < ft)) ft = c["base"].toDouble(); }
    return ft > 0 ? ft * 0.3048 / 1000 : 1.5;
}
// a mosaic extra's area to image now: its own, or with alternatives the clearest of them (all-sky camera) that is above min-alt now and in an hour.
// `avoid` is an area that has just stood aside for cloud. Returns the options for cmdMosaic, or {} when none is clear (or the camera cannot tell and only `avoid` is left).
QJsonObject pickMosaicArea(const QJsonObject& e, const QString& avoid, QJsonObject* why)
{
    const QJsonObject o = e["options"].toObject();
    struct Cand { QJsonObject opt; double clear = -1, alt = 0, az = 0, score = 0; };
    QList<Cand> cs;
    QJsonObject own = o; if (!own.contains("name")) own["name"] = e["object"].toString(); own.remove("alternatives"); cs.append({own});
    if (o["alternatives"].toString() == "auto")
        for (const MosaicArea& m : mosaicAreas()) if (QString(m.name) != own["name"].toString())
            cs.append({QJsonObject{{"name", m.name}, {"ra-hours", m.raHours}, {"dec-deg", m.decDeg}, {"width", m.w}, {"height", m.h}, {"visit", own["visit"].toDouble(3)}}});
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const double sunAlt = Astro::altAz(Astro::sunPosition(now), g_run.o.site, now).alt;
    const QJsonObject sky = cs.size() > 1 ? Weather::allSkyNow(originDataDir(), sunAlt) : QJsonObject();
    const double minAlt = own.contains("min-alt") ? own["min-alt"].toDouble() : 30, base = cloudBaseKm();
    QJsonArray report; const Cand* best = nullptr;
    for (Cand& c : cs) {
        const Astro::Equatorial eq{c.opt["ra-hours"].toDouble(), c.opt["dec-deg"].toDouble()};
        const Astro::AltAz a = Astro::altAz(eq, g_run.o.site, now), a1 = Astro::altAz(eq, g_run.o.site, now.addSecs(3600));
        c.alt = a.alt; c.az = a.az;
        if (sky["ok"].toBool()) {
            double ac, zc; toCameraView(a.alt, a.az, base, &ac, &zc); c.clear = clearNear(sky, ac, zc);
            // low cloud puts the patch on the telescope's line of sight low in the camera's sky, where it tests no stars: then the whole sky's share stands in
            // (75% of the stars seen counts as clear, as in allSkyStars)
            if (c.clear < 0) c.clear = std::clamp(sky["visible_frac"].toDouble() / 0.75, 0.0, 1.0);
        }
        const QString name = c.opt["name"].toString();
        const bool up = a.alt >= minAlt + 5 && a1.alt >= minAlt;
        // frames near the zenith are cut short by field rotation (the Heart at 79 deg: 5 s, 3-12 stars a frame, 4 Nov 2026): an area that allows full frames is worth more
        const Planner::RotLimit rl = Planner::maxExposure(eq.raHours, eq.decDeg, g_run.o.site, now, 2.0);
        const double tmax = std::isfinite(rl.tMax) ? rl.tMax : 60, expoFactor = 0.4 + 0.6 * std::min(1.0, tmax / 15.0);
        c.score = ((c.clear < 0 ? 0.5 : c.clear) + (&c == &cs[0] ? 0.1 : 0)) * expoFactor;       // unknown counts as middling; the booked area is preferred a little
        report.append(QJsonObject{{"name", name}, {"alt", std::round(a.alt)}, {"az", std::round(a.az)}, {"clear", c.clear < 0 ? QJsonValue() : QJsonValue(std::round(c.clear * 100) / 100)}, {"up", up},
                                  {"exposure_limit_s", std::round(tmax * 10) / 10}, {"score", std::round(c.score * 100) / 100}});
        if (!up || name == avoid) continue;
        if (!best || c.score > best->score) best = &c;
    }
    if (why) *why = QJsonObject{{"cloud_base_km", base}, {"allsky", sky["ok"].toBool() ? QString("%1 of %2 stars seen").arg(sky["visible"].toInt()).arg(sky["tested"].toInt()) : sky["error"].toString()}, {"areas", report}};
    if (!best) return {};
    if (cs.size() > 1 && sky["ok"].toBool() && best->clear >= 0 && best->clear < 0.5) return {};   // the camera says none of them is clear
    if (!avoid.isEmpty() && best->clear < 0) return {};                                           // after cloud, switch only to an area seen to be clear
    return best->opt;
}

bool runExtra(const QJsonObject& e)
{
    const QString id = e["id"].toString();
    const QDateTime end = [&] { const QTime t = QTime::fromString(e["end"].toString(), "HH:mm"); QDate d = QDate::fromString(g_run.night, Qt::ISODate); if (t.hour() < 12) d = d.addDays(1); return QDateTime(d, t, g_run.zone); }();
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) { runLog("extra_refused", {{"extra", e}, {"why", who}}); return false; }
    runLog("extra_start", {{"extra", e}});
    QJsonObject r;
    if (e["kind"].toString("track") == "track") {
        const Cmd* tc = nullptr; for (const Cmd& c : commands()) if (c.name == "track") tc = &c;
        Parsed tp; const QJsonObject o = e["options"].toObject();
        for (auto it = o.begin(); it != o.end(); ++it) if (!(it.value().isBool() && !it.value().toBool())) tp.v[it.key()] = it.value().toVariant();
        tp.v["name"] = e["object"].toString(); tp.v["inside-run"] = true;
        if (!tp.v.contains("hours")) tp.v["hours"] = std::max(0.1, QDateTime::currentDateTimeUtc().secsTo(end) / 3600.0);
        r = cmdTrack(tp, *tc);
    } else if (e["kind"].toString() == "mosaic") {
        // the booked area, or (with "alternatives": "auto") the clearest large area by the all-sky camera; one that stands aside for cloud hands over to another clear one
        const Cmd* mc = nullptr; for (const Cmd& c : commands()) if (c.name == "mosaic") mc = &c;
        QString avoid;
        for (int attempt = 0; attempt < 3; ++attempt) {
            QJsonObject why; const QJsonObject o = pickMosaicArea(e, avoid, &why);
            runLog("mosaic_pick", {{"avoid", avoid}, {"picked", o["name"]}, {"why", why}});
            if (o.isEmpty()) { r = attempt == 0 ? QJsonObject{{"ok", true}, {"why", "cloudy"}, {"note", "no mosaic area is clear"}} : r; break; }
            Parsed mp;
            for (auto it = o.begin(); it != o.end(); ++it) if (!(it.value().isBool() && !it.value().toBool())) mp.v[it.key()] = it.value().toVariant();
            mp.v["inside-run"] = true;
            if (!mp.v.contains("hours")) mp.v["hours"] = std::max(0.1, QDateTime::currentDateTimeUtc().secsTo(end) / 3600.0);
            r = cmdMosaic(mp, *mc);
            if (r["why"].toString() != "cloudy") break;
            avoid = o["name"].toString();
        }
    } else r = failure("unknown extra kind " + e["kind"].toString());
    // a session refused for something that may pass (not initialised, the object still low) is retried at the next poll until its end; anything else is done
    const QString err = r["error"].toString();
    const bool cloudy = r["ok"].toBool() && r["why"].toString() == "cloudy";       // a mosaic standing aside for cloud: back to the plan, offered again in 20 min
    const bool stopped = r["ok"].toBool() && r["why"].toString() == "stop requested"; // the run was stopped (to restart it, say): a relaunched run takes the session up again
    const bool retry = cloudy || (!r["ok"].toBool() && (err.contains("not initialised") || err.contains("under --min-alt") || err.contains("not connected") || err.contains("too early")));
    if (cloudy) g_extraCooldown[id] = QDateTime::currentDateTimeUtc().addSecs(20 * 60);
    if (!retry && !stopped) {
        QJsonObject done = readJsonFile(originDataDir() + "/extras_done.json");
        done[id] = QJsonObject{{"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"result", r}};
        QSaveFile f(originDataDir() + "/extras_done.json"); if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(done).toJson()); f.commit(); }
    }
    runLog("extra_end", {{"id", id}, {"result", r}, {"will_retry", retry}});
    if (retry && !cloudy) sleepMs(60000);
    return r["ok"].toBool();
}

QJsonObject cmdExtras(const Parsed& p, const Cmd& c)
{
    Q_UNUSED(c)
    QFile f(extrasPath()); QJsonArray list;
    if (f.open(QIODevice::ReadOnly)) { list = QJsonDocument::fromJson(f.readAll()).array(); f.close(); }
    const QString action = str(p, "action", "list");
    const QJsonObject done = readJsonFile(originDataDir() + "/extras_done.json");
    auto save = [&] { QDir().mkpath(QFileInfo(extrasPath()).absolutePath()); QSaveFile o(extrasPath()); if (!o.open(QIODevice::WriteOnly)) return false; o.write(QJsonDocument(list).toJson()); return o.commit(); };
    if (action == "add") {
        if (!p.v.contains("night") || !p.v.contains("end") || !p.v.contains("object")) return failure("add needs --night YYYY-MM-DD, --end HH:MM and --object");
        QJsonObject opts; if (p.v.contains("options")) { const QJsonDocument d = QJsonDocument::fromJson(str(p, "options").toUtf8()); if (!d.isObject()) return failure("--options must be a JSON object"); opts = d.object(); }
        const QString id = p.v.contains("id") ? str(p, "id") : str(p, "object").toLower().replace(QRegularExpression("[^a-z0-9]+"), "_") + "_" + QString(str(p, "night")).remove('-');
        for (const QJsonValue& v : list) if (v.toObject()["id"].toString() == id) return failure("there is already an extra " + id);
        const QJsonObject e{{"id", id}, {"night", str(p, "night")}, {"start", str(p, "start", "dark")}, {"end", str(p, "end")}, {"kind", str(p, "kind", "track")}, {"object", str(p, "object")}, {"options", opts}};
        list.append(e);
        if (!save()) return failure("cannot write " + extrasPath());
        return {{"ok", true}, {"added", e}, {"file", extrasPath()}};
    }
    if (action == "remove") {
        QJsonArray kept; bool hit = false;
        for (const QJsonValue& v : list) { if (v.toObject()["id"].toString() == str(p, "id")) hit = true; else kept.append(v); }
        if (!hit) return failure("no extra " + str(p, "id"));
        list = kept; if (!save()) return failure("cannot write " + extrasPath());
        return {{"ok", true}, {"removed", str(p, "id")}};
    }
    QJsonArray out; for (const QJsonValue& v : list) { QJsonObject e = v.toObject(); if (done.contains(e["id"].toString())) e["done"] = done[e["id"].toString()]; out.append(e); }
    return {{"ok", true}, {"file", extrasPath()}, {"extras", out}};
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// flats: frames of a uniformly lit sky at the current pointing, exposure adapted to a fixed signal level, then analysed (FlatAnalyzer). No motion.
// ---------------------------------------------------------------------------------------------------------------------------------------
QString flatsRequestPath() { return QDir::homePath() + "/.config/origin/flats_request.json"; }

QJsonObject cmdFlats(const Parsed& p, const Cmd& c)
{
    if (p.v.contains("cancel")) { const bool had = QFile::remove(flatsRequestPath()); return {{"ok", true}, {"cancelled", had}}; }
    if (p.v.contains("pending")) { const QJsonObject r = readJsonFile(flatsRequestPath()); return {{"ok", true}, {"pending", r.isEmpty() ? QJsonValue(false) : QJsonValue(r)}}; }
    if (p.v.contains("next-dawn")) {
        QJsonObject r{{"requested", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"frames", int(num(p, c, "frames"))}, {"target_adu", num(p, c, "target-adu")}, {"max_exposure", num(p, c, "max-exposure")}};
        if (p.v.contains("iso")) r["iso"] = int(num(p, c, "iso"));             // otherwise the run's own ISO, so they match the lights
        if (p.v.contains("tag")) r["tag"] = str(p, "tag");
        if (p.v.contains("no-keep")) r["no_keep"] = true;
        QDir().mkpath(QFileInfo(flatsRequestPath()).absolutePath());
        QSaveFile f(flatsRequestPath()); if (!(f.open(QIODevice::WriteOnly) && f.write(QJsonDocument(r).toJson()) > 0 && f.commit())) return failure("cannot write " + flatsRequestPath());
        return {{"ok", true}, {"remembered", r}, {"file", flatsRequestPath()}, {"note", "taken at the end of the next unattended run that lasts until dawn"}};
    }
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (call("sequence", {{"action", "status"}}, 10000)["status"].toObject()["active"].toBool()) return failure("a sequence is running");
    const int n = std::max(2, int(num(p, c, "frames"))), iso = int(num(p, c, "iso")); const double target = num(p, c, "target-adu"), maxExp = num(p, c, "max-exposure");
    const QString filt = call("filter", {}, 10000)["filter"].toString().toLower().remove(QRegularExpression("[^a-z0-9]"));    // flats belong to a filter: it leads the default tag
    const QString tag = p.v.contains("tag") ? str(p, "tag") : QString("%1iso%2_%3").arg(filt.isEmpty() ? QString() : filt + "_").arg(iso).arg(QDateTime::currentDateTime().toString("yyyyMMdd_HHmm"));
    const QString outDir = originDataDir() + "/flats", rawDir = outDir + "/raw_" + tag; QDir().mkpath(rawDir);
    call("manual", {}, 15000);
    double expo = 0.001; QJsonObject fs;
    for (int k = 0; k < 8; ++k) {                                       // find the exposure that puts the sky about `target` ADU above black
        fs = call("frame_stats", {{"exposure", expo}, {"iso", iso}, {"binning", 1}, {"target_adu", target}, {"max_exposure", maxExp}, {"dir", rawDir}}, 90000);
        if (!fs["ok"].toBool()) return failure("frame statistics failed: " + fs["error"].toString());
        const double next = fs["suggested_exposure_s"].toDouble(expo);
        note({{"flats", "finding the exposure"}, {"exposure_s", expo}, {"median_adu", fs["median_adu"]}, {"next_s", next}});
        if (std::abs(std::log10(next / expo)) < 0.08) break;
        if (fs["median_adu"].toDouble() - 4985 < 200 && expo >= maxExp * 0.99) return failure(QString("too dark for flats even at %1 s (median %2 ADU)").arg(expo).arg(fs["median_adu"].toDouble()));
        expo = next;
    }
    QStringList files; QJsonArray log;
    for (int i = 0; i < n; ++i) {
        const QJsonObject s = call("snapshot", {{"dir", rawDir}, {"exposure", expo}, {"iso", iso}, {"binning", 1}, {"timeout", 40}}, 90000);
        if (!s["ok"].toBool()) { note({{"flats", "snapshot failed"}, {"error", s["error"]}}); continue; }
        files << s["path"].toString();
        const QJsonObject st = call("frame_stats", {{"file", s["path"]}, {"exposure", expo}, {"target_adu", target}, {"max_exposure", maxExp}}, 30000);
        log.append(QJsonObject{{"file", QFileInfo(s["path"].toString()).fileName()}, {"exposure_s", expo}, {"median_adu", st["median_adu"]}, {"saturated", st["saturated_fraction"]}});
        const double next = st["suggested_exposure_s"].toDouble(expo);
        if (std::abs(std::log10(next / expo)) > 0.1) expo = next;        // the cloud brightness drifts: follow it (the analysis normalises each frame)
    }
    QJsonObject r = analyseFlats(files, outDir, tag);
    r["tag"] = tag; r["raw_dir"] = rawDir; r["frame_log"] = log; r["iso"] = iso;
    if (p.v.contains("no-keep")) for (const QString& f : files) QFile::remove(f);
    QFile jf(outDir + "/flats_" + tag + ".json"); if (jf.open(QIODevice::WriteOnly | QIODevice::Truncate)) jf.write(QJsonDocument(r).toJson());
    return r;
}

// The end of a run that lasted until dawn, with a 'flats --next-dawn' request pending: point 75 deg up opposite the Sun (the flattest twilight sky; the mount is
// initialised and tracks), probe every 2 minutes with --max-exposure frames until the sky is at least half --target-adu above black, then take the flats as
// 'flats' does (it follows the brightening sky). The request is removed only when flats were taken; giving up (the Sun at -1 deg first, a failed goto) keeps it
// for the next night. Returns {} when nothing was pending, else the flats result. The caller parks afterwards.
QJsonObject dawnFlats()
{
    const QJsonObject req = readJsonFile(flatsRequestPath());
    if (req.isEmpty()) return {};
    if (QDateTime::currentDateTimeUtc() < g_run.darkEnd.addSecs(-3600)) { runLog("flats_skipped", {{"why", "the run ended more than an hour before dawn"}, {"dark_end", g_run.darkEnd.toString(Qt::ISODate)}}); return {}; }
    const Astro::Site site = g_run.o.site;
    auto sun = [&] { const QDateTime t = QDateTime::currentDateTimeUtc(); return Astro::altAz(Astro::sunPosition(t), site, t); };
    const int iso = req.contains("iso") ? req["iso"].toInt() : g_run.iso;
    const double target = req["target_adu"].toDouble(20000), maxExp = req["max_exposure"].toDouble(2);
    auto end = [&](const QJsonObject& r) { runLog("flats_end", {{"ok", r["ok"]}, {"tag", r["tag"]}, {"error", r["error"]}, {"sun_alt", sun().alt}}); return r; };
    runLog("flats_start", {{"request", req}, {"iso", iso}, {"sun_alt", sun().alt}});
    g_run.current = {{"flats", "dawn"}}; writeRunState("flats");
    // autorun counts a run whose run_state.json is 3 minutes old as dead; waiting for the twilight and 'flats' itself take longer than that without a word
    std::atomic<bool> beat{true};
    std::thread heart([&beat, st = readJsonFile(originDataDir() + "/run_state.json")]() mutable {
        for (int k = 0; beat; ++k) {
            QThread::msleep(1000);
            if (k % 60 != 59) continue;
            st["updated"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
            QSaveFile f(originDataDir() + "/run_state.json"); if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(st).toJson()); f.commit(); }
        }
    });
    struct Join { std::atomic<bool>& b; std::thread& t; ~Join() { b = false; t.join(); } } joinHeart{beat, heart};
    const QJsonObject g = gotoAltAz(75, std::fmod(sun().az + 180, 360), site, 240);
    if (!g["ok"].toBool()) return end(failure("goto for the flats failed: " + g["error"].toString()));
    waitIdle(180);
    call("manual", {}, 15000);
    const QString probeDir = originDataDir() + "/flats/probe"; QDir().mkpath(probeDir);
    while (true) {
        Control k; if (takeControl(&k) && k.action == "stop") { g_run.stop = true; return end(failure("stop requested")); }
        if (sun().alt > -1) return end(failure("the Sun rose before the sky was bright enough"));
        const QJsonObject fs = call("frame_stats", {{"exposure", maxExp}, {"iso", iso}, {"binning", 1}, {"target_adu", target}, {"max_exposure", maxExp}, {"dir", probeDir}}, 90000);
        runLog("flats_probe", {{"ok", fs["ok"]}, {"error", fs["error"]}, {"median_adu", fs["median_adu"]}, {"exposure_s", maxExp}, {"sun_alt", sun().alt}});
        if (fs["ok"].toBool() && fs["median_adu"].toDouble() - 4985 >= 0.5 * target) break;
        sleepMs(120000);
    }
    for (const QFileInfo& f : QDir(probeDir).entryInfoList(QDir::Files)) QFile::remove(f.absoluteFilePath());
    const Cmd* fc = nullptr; for (const Cmd& c : commands()) if (c.name == "flats") fc = &c;
    Parsed fp; fp.v["frames"] = req["frames"].toInt(16); fp.v["iso"] = iso; fp.v["target-adu"] = target; fp.v["max-exposure"] = maxExp;
    if (req.contains("tag")) fp.v["tag"] = req["tag"].toString();
    if (req["no_keep"].toBool()) fp.v["no-keep"] = true;
    QJsonObject r = cmdFlats(fp, *fc);
    if (r["ok"].toBool()) {
        QJsonObject rq = req; rq["done"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate); rq["tag"] = r["tag"];
        QSaveFile f(originDataDir() + "/flats/last_dawn_request.json"); if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(rq).toJson()); f.commit(); }
        QFile::remove(flatsRequestPath());
    }
    return end(r);
}

QJsonObject cmdFlatAnalyze(const Parsed& p, const Cmd&)
{
    QStringList files;
    if (p.v.contains("files")) files = str(p, "files").split(',', Qt::SkipEmptyParts);
    else if (p.v.contains("dir")) for (const QString& f : QDir(str(p, "dir")).entryList({"*.fits"}, QDir::Files, QDir::Name)) files << str(p, "dir") + "/" + f;
    if (files.size() < 2) return failure("give --dir (with at least 2 FITS files) or --files");
    return analyseFlats(files, originDataDir() + "/flats", str(p, "tag", "analysis"));
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// survey: while waiting for darkness, sample the places the night's plan will use and judge each view. A tree line or roof in the frame shows as a dark silhouette against
// the bright twilight sky: either the whole frame is much darker than the other samples (blocked) or the frame is far from uniform (partly blocked). Evidence goes to the
// learned obstruction map (which the planner already uses once a bin has been bad on two nights), to survey_<night>.json, and as one picture per sample.
// ---------------------------------------------------------------------------------------------------------------------------------------
bool pidAlive(qint64 pid);
// true while an unattended run reports itself in run_state.json (its process is alive and it wrote the file in the last 3 minutes)
bool runActive()
{
    const QJsonObject st = readJsonFile(originDataDir() + "/run_state.json");
    if (st["phase"].toString() == "finished") return false;
    const QDateTime upd = parseZ(st["updated"].toString());
    return upd.isValid() && upd.secsTo(QDateTime::currentDateTimeUtc()) < 180 && pidAlive(qint64(st["pid"].toDouble()));
}

QJsonObject cmdSurvey(const Parsed& p, const Cmd& c)
{
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    o.minQuality = p.v.contains("min-quality") ? o.minQuality : 0.2;
    const QJsonObject S = Planner::schedule(o);
    if (!S["ok"].toBool()) return S;
    const QString night = S["night"].toString();
    // candidate places: block start, middle and end, and the first two backups of each block
    struct Pt { double az, alt; QString what; int visits = 0; };
    QList<Pt> cand;
    const QString arcTarget = str(p, "target", "");
    if (!arcTarget.isEmpty()) {
        // the target's own track: its alt/az at times spread across its window for tonight (dense at the start, where it is low and the house is), nothing random
        const QJsonObject tg = Planner::findTarget(o, arcTarget);
        if (!tg["ok"].toBool(true) || !tg.contains("ra_hours")) return failure("target not observable tonight: " + arcTarget);
        const QDateTime w0 = parseZ(tg["window_start"].toString()), w1 = parseZ(tg["window_end"].toString());
        const double span = w0.secsTo(w1) / 60.0;
        for (double m : {0.0, 8.0, 16.0, 30.0, 50.0, 80.0, 120.0, 180.0, 240.0, span}) {
            if (m > span) continue;
            const QDateTime t = w0.addSecs(qint64(m * 60)); const Astro::AltAz aa = Astro::altAz({tg["ra_hours"].toDouble(), tg["dec_deg"].toDouble()}, o.site, t);
            cand.append({aa.az, aa.alt, QString("%1 at %2 UTC").arg(tg["key"].toString(), t.toString("HH:mm"))});
            if (m == 0.0) { cand.append({aa.az, aa.alt - 5, "edge check: 5 deg below the track's start"}); cand.append({aa.az, aa.alt + 4, "edge check: 4 deg above the track's start"}); }
        }
    }
    else for (const QJsonValue& bv : S["plan"].toArray()) {
        const QJsonObject b = bv.toObject(); const QString name = b["name"].toString(b["key"].toString());
        const double a0 = b["az_start"].toDouble(), a1 = b["az_end"].toDouble(), h0 = b["alt_start"].toDouble(), h1 = b["alt_end"].toDouble();
        const double dAz = std::remainder(a1 - a0, 360.0);
        cand.append({a0, h0, name + " (start)"}); cand.append({std::fmod(a0 + dAz / 2 + 360.0, 360.0), (h0 + h1) / 2, name + " (middle)"}); cand.append({a1, h1, name + " (end)"});
        int nb = 0; for (const QJsonValue& kv : b["backups"].toArray()) { if (nb++ >= 2) break; const QJsonObject k = kv.toObject(); cand.append({k["az"].toDouble(), k["alt"].toDouble(), k["name"].toString() + " (backup)"}); }
    }
    QList<Pt> uniq;
    for (const Pt& q : cand) {
        if (q.alt < 22 || q.alt > 85) continue;
        bool dup = false; for (const Pt& u : uniq) if (std::abs(std::remainder(u.az - q.az, 360.0)) < (arcTarget.isEmpty() ? 8 : 2.5) && std::abs(u.alt - q.alt) < (arcTarget.isEmpty() ? 8 : 2.5)) dup = true;
        if (!dup) uniq.append(q);
    }
    if (uniq.isEmpty()) return failure("the plan has nothing to sample");
    // unvisited places first: how often has the learned obstruction map (10 deg x 5 deg bins) seen each place? Fewest visits first, random order within equal counts.
    QJsonObject bins; { QFile mf(originDataDir() + "/sky_map.json"); if (mf.open(QIODevice::ReadOnly)) bins = QJsonDocument::fromJson(mf.readAll()).object()["bins"].toObject(); }
    for (Pt& q : uniq) {
        const QJsonObject b = bins[QString("%1_%2").arg(int(std::floor(q.az / 10.0)) * 10).arg(int(std::floor(q.alt / 5.0)) * 5)].toObject();
        q.visits = b["good"].toInt() + b["bad"].toInt() + b["cloud"].toInt() + b["unk"].toInt();
    }
    if (arcTarget.isEmpty()) {
    std::mt19937 rng(p.v.contains("seed") ? uint32_t(str(p, "seed").toInt()) : uint32_t(QDate::fromString(night, Qt::ISODate).toJulianDay()));
    std::shuffle(uniq.begin(), uniq.end(), rng);
    std::stable_sort(uniq.begin(), uniq.end(), [](const Pt& a, const Pt& b) { return a.visits < b.visits; });
    uniq = uniq.mid(0, std::max(1, int(num(p, c, "samples"))));
    std::sort(uniq.begin(), uniq.end(), [](const Pt& a, const Pt& b) { return a.az < b.az; });       // sweep in azimuth: least slewing
    }
    QJsonArray plan; for (const Pt& q : uniq) plan.append(QJsonObject{{"az", std::round(q.az)}, {"alt", std::round(q.alt)}, {"for", q.what}, {"bin_visits", q.visits}});
    if (p.v.contains("dry-run")) return {{"ok", true}, {"dry_run", true}, {"night", night}, {"samples", plan}};

    const QDateTime t0 = QDateTime::currentDateTimeUtc();
    const double sunNow = Astro::altAz(Astro::sunPosition(t0), o.site, t0).alt;
    if (sunNow > num(p, c, "sun-limit")) return failure(QString("too early: the Sun is at %1 deg (the survey needs it below %2)").arg(sunNow, 0, 'f', 1).arg(num(p, c, "sun-limit"), 0, 'f', 0));
    { QProcess pg; pg.start("pgrep", {"-x", "CelestronOrigin"}); pg.waitForFinished(3000); if (pg.exitCode() == 0) return failure("the GUI app is running; it holds the telescope"); }
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) return failure(who);
    if (!initialised()) return failure("the telescope is not initialised (mount not aligned, or TaskController not ready); initialize first");
    if (call("sequence", {{"action", "status"}}, 10000)["status"].toObject()["active"].toBool()) return failure("a sequence is running");
    if (!g_surveyInRun && runActive()) return failure("an unattended run is in progress; it holds the telescope");

    const QString dir = originDataDir() + "/survey/" + night; QDir().mkpath(dir);
    QJsonArray results; QList<double> rates;
    call("manual", {}, 15000);
    for (const Pt& q : uniq) {
        if (t0.secsTo(QDateTime::currentDateTimeUtc()) > num(p, c, "max-minutes") * 60) { note({{"survey", "out of time; stopping"}}); break; }
        if (g_surveyAbort && g_surveyAbort()) { note({{"survey", "the run needs the telescope; stopping"}}); break; }
        const QJsonObject g = gotoAltAz(q.alt, q.az, o.site, 240);
        QJsonObject r{{"az", std::round(q.az)}, {"alt", std::round(q.alt)}, {"for", q.what}};
        if (!g["ok"].toBool()) { r["error"] = "goto failed: " + g["error"].toString(); results.append(r); note({{"survey", "goto failed"}, {"at", r}}); continue; }
        const QDateTime now = QDateTime::currentDateTimeUtc(); const double depr = std::max(0.0, -Astro::altAz(Astro::sunPosition(now), o.site, now).alt);
        double expo = std::clamp(3.0 * std::pow(10.0, 0.4 * (depr - 12.0)), 1e-5, 6.0); QJsonObject fs;
        for (int k = 0; k < 4; ++k) {                                       // find an exposure that neither saturates nor starves the frame
            if (k == 3) sleepMs(16000);                                     // the picture of a frame is written at most every 15 s: make sure the last one is
            fs = call("frame_stats", {{"exposure", expo}, {"iso", int(num(p, c, "iso"))}, {"binning", 1}}, 90000);
            const QString v = fs["verdict"].toString();
            if ((v == "too_bright" || v == "too_short") && std::abs(std::log10(fs["suggested_exposure_s"].toDouble(expo) / expo)) > 0.15) { expo = fs["suggested_exposure_s"].toDouble(expo); continue; }
            if (k < 2) { sleepMs(16000); fs = call("frame_stats", {{"exposure", expo}, {"iso", int(num(p, c, "iso"))}, {"binning", 1}}, 90000); }
            break;
        }
        if (!fs["ok"].toBool()) { r["error"] = fs["error"]; results.append(r); continue; }
        const QJsonObject pc = fs["percentiles"].toObject(); const double black = fs["black_level"].toDouble(4985), p50 = std::max(1.0, pc["p50"].toDouble() - black);
        r["exposure_s"] = expo; r["median_adu"] = fs["median_adu"]; r["sky_rate"] = fs["sky_rate_adu_per_s"]; r["saturated"] = fs["saturated_fraction"];
        r["spread"] = std::round((pc["p95"].toDouble() - pc["p5"].toDouble()) / p50 * 100) / 100; r["stars"] = fs["stars"]; r["verdict_frame"] = fs["verdict"];
        rates.append(fs["sky_rate_adu_per_s"].toDouble());
        const QString pic = dir + QString("/az%1_alt%2.png").arg(int(std::round(q.az)), 3, 10, QChar('0')).arg(int(std::round(q.alt)), 2, 10, QChar('0'));
        QFile::remove(pic); if (QFile::copy(originDataDir() + "/previews/last_frame.png", pic)) r["picture"] = pic;
        results.append(r); note({{"survey", "sampled"}, {"at", r}});
    }
    // judge: much darker than the other samples, or far from uniform
    std::sort(rates.begin(), rates.end()); const double ref = rates.size() >= 4 ? rates[rates.size() / 2] : 0;
    int blocked = 0; QJsonArray out;
    for (const QJsonValue& rv : results) {
        QJsonObject r = rv.toObject();
        if (r.contains("sky_rate")) {
            const double ratio = ref > 0 ? r["sky_rate"].toDouble() / ref : 1.0; r["ratio_to_median"] = std::round(ratio * 100) / 100;
            // the uniformity test needs a bright twilight sky: spread is (p95 - p5) / median above black, and on a dark sky the median is a few hundred ADU, so read noise and stars alone
            // put every frame over 0.6. The survey can only start at Sun -12 (the slew guard), and on 2026-12-11 it called all 28 places "silhouette", near-zenith frames with 300 stars
            // included, which went into the obstruction map. Below 2000 ADU of sky only "much darker than the others" counts.
            const double skyAdu = r["median_adu"].toDouble() - 4985;
            // a frame full of stars is open sky whatever its brightness: the twilight fades during the survey, so the later places are "much darker" than the median, and on
            // 11 Dec-1 Jan 44 of 50 "obstructed" places had 50-300 stars (high in the north-west among them), which went into the obstruction map
            QString why; const bool starry = r["stars"].toInt() >= 50;
            if (starry) ; else if (ratio < 0.35) why = "much darker than the other samples"; else if (skyAdu >= 2000 && r["spread"].toDouble() > 0.6) why = "frame far from uniform (silhouette)";
            r["obstructed"] = !why.isEmpty(); if (!why.isEmpty()) { r["why"] = why; ++blocked; }
            call("sky_note", {{"az", r["az"]}, {"alt", r["alt"]}, {"obstructed", !why.isEmpty()}}, 10000);
        }
        out.append(r);
    }
    QJsonObject res{{"ok", true}, {"night", night}, {"sun_alt_start", sunNow}, {"sampled", int(rates.size())}, {"obstructed", blocked}, {"median_sky_rate", ref}, {"samples", out}, {"pictures", dir}};
    QFile f(originDataDir() + "/survey_" + QString(night).remove('-') + ".json"); if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(res).toJson());
    return res;
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// sky-survey: how bright is the sky, and where. A fixed grid of places (not the plan's), one frame each; the sky rate (ADU/s) gives the brightness relative to the darkest
// place, and in mag/arcsec^2 when the instrument's zero point is given. Stars per frame hint at transparency. The Moon's separation is recorded with each place.
// ---------------------------------------------------------------------------------------------------------------------------------------
double horizonMinAlt(const QString& file, double az, double flat)
{
    const QJsonArray pts = readJsonFile(file)["points"].toArray();
    if (pts.size() < 2) return flat;
    QList<QPair<double, double>> v; for (const QJsonValue& q : pts) v.append({q.toArray()[0].toDouble(), q.toArray()[1].toDouble()});
    std::sort(v.begin(), v.end());
    for (int i = 0; i < v.size(); ++i) {
        const auto a = v[i], b = i + 1 < v.size() ? v[i + 1] : qMakePair(v[0].first + 360, v[0].second);
        double x = az; if (x < a.first) x += 360;
        if (x >= a.first && x <= b.first) return a.second + (b.second - a.second) * (x - a.first) / std::max(1e-9, b.first - a.first);
    }
    return v[0].second;
}

QJsonObject cmdSkySurvey(const Parsed& p, const Cmd& c)
{
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    const QString night = o.date.toString(Qt::ISODate);
    struct Pt { double alt, az; };
    QList<Pt> grid = {{80, 180}};
    for (double az : {45.0, 135.0, 225.0, 315.0}) grid.append({65, az});
    for (double az = 0; az < 360; az += 45) grid.append({45, az});
    QList<Pt> pts; QJsonArray skipped;
    for (const Pt& q : grid) {
        const double lim = horizonMinAlt(o.horizonFile, q.az, o.minAlt);
        if (q.alt < lim + 3) skipped.append(QJsonObject{{"alt", q.alt}, {"az", q.az}, {"why", QString("below the horizon profile (%1 deg)").arg(lim, 0, 'f', 0)}}); else pts.append(q);
    }
    std::sort(pts.begin(), pts.end(), [](const Pt& a, const Pt& b) { return a.alt != b.alt ? a.alt > b.alt : a.az < b.az; });
    QJsonArray plan; for (const Pt& q : pts) plan.append(QJsonObject{{"alt", q.alt}, {"az", q.az}});
    if (p.v.contains("dry-run")) return {{"ok", true}, {"dry_run", true}, {"night", night}, {"places", plan}, {"skipped", skipped}};

    const QDateTime t0 = QDateTime::currentDateTimeUtc();
    const double sunNow = Astro::altAz(Astro::sunPosition(t0), o.site, t0).alt;
    if (sunNow > num(p, c, "sun-limit")) return failure(QString("too early: the Sun is at %1 deg (the sky survey needs it below %2)").arg(sunNow, 0, 'f', 1).arg(num(p, c, "sun-limit"), 0, 'f', 0));
    { QProcess pg; pg.start("pgrep", {"-x", "CelestronOrigin"}); pg.waitForFinished(3000); if (pg.exitCode() == 0) return failure("the GUI app is running; it holds the telescope"); }
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) return failure(who);
    if (!initialised()) return failure("the telescope is not initialised (mount not aligned, or TaskController not ready); initialize first");
    if (call("sequence", {{"action", "status"}}, 10000)["status"].toObject()["active"].toBool()) return failure("a sequence is running");
    if (runActive()) return failure("an unattended run is in progress; it holds the telescope");

    const int iso = int(num(p, c, "iso")); double expo = num(p, c, "exposure");
    QJsonArray out; QList<double> rates;
    call("manual", {}, 15000);
    for (const Pt& q : pts) {
        if (t0.secsTo(QDateTime::currentDateTimeUtc()) > num(p, c, "max-minutes") * 60) { note({{"sky_survey", "out of time; stopping"}}); break; }
        QJsonObject r{{"alt", q.alt}, {"az", q.az}};
        const QJsonObject g = gotoAltAz(q.alt, q.az, o.site, 240);
        if (!g["ok"].toBool()) { r["error"] = "goto failed: " + g["error"].toString(); out.append(r); note({{"sky_survey", "goto failed"}, {"at", r}}); continue; }
        QJsonObject fs;
        for (int k = 0; k < 3; ++k) {                                       // an exposure that neither saturates nor starves the frame
            fs = call("frame_stats", {{"exposure", expo}, {"iso", iso}, {"binning", 1}}, 120000);
            const QString v = fs["verdict"].toString();
            if ((v == "too_bright" || v == "too_short") && std::abs(std::log10(fs["suggested_exposure_s"].toDouble(expo) / expo)) > 0.15) { expo = std::clamp(fs["suggested_exposure_s"].toDouble(expo), 0.5, 30.0); continue; }
            break;
        }
        if (!fs["ok"].toBool()) { r["error"] = fs["error"]; out.append(r); continue; }
        const QDateTime now = QDateTime::currentDateTimeUtc();
        const Astro::Equatorial here = [&] { const QJsonObject m = call("mount_status", {}, 15000)["mount"].toObject(); return Astro::Equatorial{m["Ra"].toDouble() * 12 / M_PI, m["Dec"].toDouble() * 180 / M_PI}; }();
        const double rate = fs["sky_rate_adu_per_s"].toDouble();
        r["exposure_s"] = expo; r["sky_rate"] = rate; r["stars"] = fs["stars"]; r["stars_sigma10"] = fs["stars_sigma10"]; r["saturated"] = fs["saturated_fraction"];
        r["moon_sep_deg"] = std::round(Astro::moonSeparationDeg(here, now)); r["moon_alt_deg"] = std::round(Astro::moonAltitude(o.site, now));
        r["sun_alt_deg"] = std::round(Astro::altAz(Astro::sunPosition(now), o.site, now).alt * 10) / 10; r["utc"] = now.toString(Qt::ISODate);
        if (rate > 0) rates.append(rate);
        out.append(r); note({{"sky_survey", "sampled"}, {"at", r}});
    }
    if (rates.isEmpty()) return failure("no place could be measured");
    const double darkest = *std::min_element(rates.begin(), rates.end());
    const double pixArea = 1.478 * 1.478;                                    // arcsec^2 per pixel (335 mm, 2.4 um)
    const bool abs = p.v.contains("zero-point"); const double zp = abs ? num(p, c, "zero-point") : 0;
    QJsonArray samples;
    for (const QJsonValue& v : out) {
        QJsonObject r = v.toObject();
        if (r["sky_rate"].toDouble() > 0) {
            r["delta_mag"] = std::round(-2.5 * std::log10(r["sky_rate"].toDouble() / darkest) * 100) / 100;      // 0 = darkest place; negative = brighter
            if (abs) r["mag_per_arcsec2"] = std::round((zp - 2.5 * std::log10(r["sky_rate"].toDouble() / pixArea)) * 100) / 100;
        }
        samples.append(r);
    }
    QJsonObject res{{"ok", true}, {"night", night}, {"iso", iso}, {"sampled", int(rates.size())}, {"darkest_sky_rate", darkest}, {"zero_point", abs ? QJsonValue(zp) : QJsonValue()},
                    {"note", abs ? "mag_per_arcsec2 from the given zero point" : "relative only: delta_mag is against the darkest place (give --zero-point for mag/arcsec^2)"}, {"samples", samples}, {"skipped", skipped}};
    QFile f(originDataDir() + "/sky_survey_" + QString(night).remove('-') + ".json"); if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(res).toJson());
    return res;
}

// darkSkyCheck: the run's light-pollution pass, at the start of a moonless night. Places: the bins the glare map doubts (bright on some night, not yet confirmed or cleared
// on two), the low south where the winter nebulae cross (az 150-210, 32 deg) and a reference near the zenith. Each gets one 20 s frame (10 s if that saturates; never under
// 8 s, which read low) and its sky rate goes to the daemon, which records the excess over the dark baseline in the glare map. If the reference itself reads bright the whole
// sky is hazy or lit and nothing is recorded: a hazy night must not mark the south. Writes sky_survey_<night>.json ("kind": "dark_check").
QJsonObject darkSkyCheck(const Astro::Site& site, const QString& horizonFile, double maxMinutes)
{
    struct Pt { double az, alt; QString why; };
    QList<Pt> pts{{180, 78, "reference near the zenith"}};
    QJsonObject bins; { QFile mf(originDataDir() + "/sky_map.json"); if (mf.open(QIODevice::ReadOnly)) bins = QJsonDocument::fromJson(mf.readAll()).object()["bins"].toObject(); }
    const Glare::Map gm = Glare::map(bins);
    QList<Glare::Bin> doubt; for (const Glare::Bin& g : gm.bins) if (g.alt < 60 && g.brightNights > 0 && (g.brightNights < 2 || g.normalNights < 2)) doubt.append(g);
    std::sort(doubt.begin(), doubt.end(), [](const Glare::Bin& a, const Glare::Bin& b) { return a.mean > b.mean; });   // the ones blocking most first
    for (const Glare::Bin& g : doubt.mid(0, 8)) pts.append({g.az + 5.0, g.alt + 2.5, QString("glare candidate %1 (bright %2 night(s), normal %3)").arg(g.key).arg(g.brightNights).arg(g.normalNights)});
    for (double az : {150.0, 165.0, 180.0, 195.0, 210.0}) pts.append({az, 32.0, "low south (winter nebulae)"});
    QList<Pt> use; QJsonArray skipped;
    for (const Pt& q : pts) {
        const double lim = horizonMinAlt(horizonFile, q.az, 20);
        bool dup = false; for (const Pt& u : use) if (std::abs(std::remainder(u.az - q.az, 360.0)) < 6 && std::abs(u.alt - q.alt) < 4) dup = true;
        if (q.alt < std::max(22.0, lim + 2)) skipped.append(QJsonObject{{"az", q.az}, {"alt", q.alt}, {"why", "below the horizon profile"}}); else if (!dup) use.append(q);
    }
    std::stable_sort(use.begin() + 1, use.end(), [](const Pt& a, const Pt& b) { return a.az < b.az; });   // the reference first, then a sweep in azimuth
    if (!call("status", {}, 10000)["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    if (!initialised()) return failure("the telescope is not initialised");
    const QDateTime t0 = QDateTime::currentDateTimeUtc(); const int iso = 800;
    QJsonArray out; int recorded = 0; bool hazy = false; double refExcess = std::nan("");
    call("manual", {}, 15000);
    for (int k = 0; k < use.size(); ++k) {
        const Pt& q = use[k];
        if (t0.secsTo(QDateTime::currentDateTimeUtc()) > maxMinutes * 60) { note({{"dark_check", "out of time; stopping"}}); break; }
        if (g_surveyAbort && g_surveyAbort()) { note({{"dark_check", "the run needs the telescope; stopping"}}); break; }
        QJsonObject r{{"az", std::round(q.az)}, {"alt", std::round(q.alt)}, {"for", q.why}};
        const QJsonObject g = gotoAltAz(q.alt, q.az, site, 240);
        if (!g["ok"].toBool()) { r["error"] = "goto failed: " + g["error"].toString(); out.append(r); continue; }
        double expo = 20; QJsonObject fs = call("frame_stats", {{"exposure", expo}, {"iso", iso}, {"binning", 1}}, 120000);
        if (fs["verdict"].toString() == "too_bright") { expo = 10; fs = call("frame_stats", {{"exposure", expo}, {"iso", iso}, {"binning", 1}}, 120000); }
        if (!fs["ok"].toBool()) { r["error"] = fs["error"]; out.append(r); continue; }
        const double rate = fs["sky_rate_adu_per_s"].toDouble();
        r["exposure_s"] = expo; r["sky_rate"] = rate; r["stars"] = fs["stars"]; r["verdict_frame"] = fs["verdict"]; r["utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        if (k == 0) {
            // the reference: a hazy or lit sky (or thin cloud) reads bright everywhere; then this is no night to judge the glare map on
            QJsonObject sm; { QFile mf(originDataDir() + "/sky_map.json"); if (mf.open(QIODevice::ReadOnly)) sm = QJsonDocument::fromJson(mf.readAll()).object(); }
            const double base = sm["dark_rate"].toObject()[QString("iso%1").arg(iso)].toDouble();
            refExcess = base > 0 ? rate / base - 1 : std::nan(""); r["excess"] = refExcess;
            if (std::isnan(refExcess) || refExcess > gm.median + 0.4 || int(fs["stars"].toDouble()) < 30) {
                hazy = true; r["note"] = std::isnan(refExcess) ? "no dark baseline: nothing recorded" : "the zenith itself reads bright or starless: hazy or lit sky, nothing recorded";
                out.append(r); break;
            }
            out.append(r); continue;
        }
        const QJsonObject sn = call("sky_note", {{"az", q.az}, {"alt", q.alt}, {"sky_rate", rate}, {"exposure", expo}, {"iso", iso}}, 15000);
        r["recorded"] = sn["recorded"]; if (sn.contains("excess")) { r["excess"] = std::round(sn["excess"].toDouble() * 100) / 100; r["bright"] = sn["excess"].toDouble() >= gm.threshold; }
        if (sn["recorded"].toBool()) ++recorded;
        out.append(r); note({{"dark_check", "sampled"}, {"at", r}});
    }
    const QString night = Planner::currentNightDate("Europe/London").toString(Qt::ISODate);
    QJsonObject res{{"ok", true}, {"kind", "dark_check"}, {"night", night}, {"iso", iso}, {"recorded", recorded}, {"hazy", hazy}, {"reference_excess", std::isnan(refExcess) ? QJsonValue() : QJsonValue(refExcess)},
                    {"typical_excess", gm.median}, {"bright_threshold", gm.threshold}, {"samples", out}, {"skipped", skipped}};
    QFile f(originDataDir() + "/sky_survey_" + QString(night).remove('-') + ".json"); if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(res).toJson());
    return res;
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// autorun: the dusk launcher, meant for cron every 5 minutes. Each tick does the next missing step and returns; once 'run' is started for a night
// it is left alone (it logs, reconnects and e-mails itself), and is relaunched only if its process died before parking, at most 3 times.
// ---------------------------------------------------------------------------------------------------------------------------------------
bool pidAlive(qint64 pid) {
#ifdef Q_OS_UNIX
    return pid > 0 && kill(pid_t(pid), 0) == 0;
#else
    Q_UNUSED(pid); return false;
#endif
}

// ---------------------------------------------------------------------------------------------------------------------------------------
// hostalign: alignment, gotos, tracking and focus by the host, the PI.N.S. way (see HostAlign.hpp). The firmware is fake-initialised so that it takes
// tracks; the pointing comes from plate solves fitted with HostAlign::Model; the mount moves by timed rate slews checked against its encoders, within
// the cord-wrap limit; tracks go to the firmware as TargetTrack paths in its own (fake) frame; focus is a host V-curve fitted with a hyperbola.
// State: <dir>/host_model.json (the points and the model) and <dir>/cordwrap.json (cable-neutral), dir = $ORIGIN_HOSTALIGN_DIR or ~/.config/origin.
// ---------------------------------------------------------------------------------------------------------------------------------------
namespace HA {

// The clock for hostalign. On the simulator only (a loopback host), ORIGIN_SIM_TIME_OFFSET_S shifts it, as the simulator shifts its sky, to rehearse a night by day.
bool g_loopback = false;
QDateTime now()
{
    const QDateTime t = QDateTime::currentDateTimeUtc();
    return g_loopback ? t.addMSecs(qint64(qEnvironmentVariable("ORIGIN_SIM_TIME_OFFSET_S", "0").toDouble() * 1000)) : t;
}

struct Ctx {
    Astro::Site site; QString dir; HostAlign::CordWrap wrap; HostAlign::Calibration cal;
    double pressure = 1010, tempC = 10; bool loopback = false;
    QString calPath() const { return dir + "/host_model.json"; }
    void save() const {
        QSaveFile f(calPath());
        QJsonObject o = cal.toJson(); o["saved"] = HA::now().toString(Qt::ISODate);
        o["site"] = QJsonObject{{"lat_deg", site.latDeg}, {"lon_deg", site.lonDeg}};
        if (f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(o).toJson()); f.commit(); }
    }
};

QString stateDir() { return qEnvironmentVariable("ORIGIN_HOSTALIGN_DIR", QDir::homePath() + "/.config/origin"); }

// rates for moves under encoder feedback and their speeds, deg/s (PI.N.S., measured 2026-11-07): {rate, speed, used above this error}
struct Rung { int rate; double speed, above; };
const Rung kLadder[] = {{9, 4.0, 8}, {8, 2.0, 3}, {7, 0.97, 0.8}, {6, 0.27, 0}};
const double kTolerance = 0.05;      // deg, for the reserve rate ladder
const double kArrived = 0.5;         // deg: an alt/az goto this close has arrived; the plate solve, not the encoders, says exactly where

bool encoders(Ctx& c, double* e0, double* e1, QJsonObject* mountOut = nullptr)
{
    const QJsonObject r = call("mount_status", {{"fresh", true}}, 15000);
    const QJsonObject m = r["mount"].toObject();
    if (!r["ok"].toBool() || !m.contains("Enc0") || !m.contains("Enc1")) return false;
    *e0 = HostAlign::wrap180(m["Enc0"].toDouble() * 180.0 / M_PI); *e1 = HostAlign::wrap180(m["Enc1"].toDouble() * 180.0 / M_PI);
    c.wrap.update(*e0);
    if (mountOut) { *mountOut = m; if (r.contains("tilt_alt_deg")) (*mountOut)["tilt_alt_deg"] = r["tilt_alt_deg"]; }
    return true;
}

bool step(double error, int* rate, double* secs)
{
    if (std::fabs(error) < kTolerance) return false;
    const Rung* r = &kLadder[3];
    for (const Rung& g : kLadder) if (std::fabs(error) > g.above || g.rate == 6) { r = &g; break; }
    *rate = (error > 0 ? 1 : -1) * r->rate;
    *secs = std::max(0.15, std::fabs(error) / r->speed - (r->rate >= 8 ? 0.8 : 0));     // the fast rates take about 0.8 s to stop
    return true;
}

void halt() { call("slew_rates", {{"alt", 0}, {"azm", 0}}, 8000); sleepMs(300); call("slew_rates", {{"alt", 0}, {"azm", 0}}, 8000); }

// Both axes at once by timed rate moves, checked against the encoders, up to 10 rounds. Azimuth is planned in the cable count, never across the far side.
QString ensureFirmwareReady(const Astro::Site& site);

// The coarse part of a move by an alt/az goto (sent as GotoRaDec since 2026-11-30, GotoAltAzm before), in its (fake-initialised) frame = encoders + two constants read from the mount now. Legs of at
// most 120 deg of azimuth in the direction the cables need, so the firmware's shortest way is the way wanted; the encoders are polled through each leg so the
// cable count follows the move. Tracking is switched off at the end of each leg. Returns an error; the caller then finishes (or does the whole move) by rates.
QString firmwareGoto(Ctx& c, double target0, double enc1)
{
    QJsonObject m = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
    if (!m.contains("Alt") || !m.contains("Azm")) {
        if (const QString bad = ensureFirmwareReady(c.site); !bad.isEmpty()) return bad;
        m = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
        if (!m.contains("Alt") || !m.contains("Azm")) return "the firmware reports no Alt/Azm after a fake initialisation";
    }
    const double altOff = HostAlign::wrap180((m["Alt"].toDouble() - m["Enc1"].toDouble()) * 180.0 / M_PI);
    const double azOff = (m["Azm"].toDouble() - m["Enc0"].toDouble()) * 180.0 / M_PI;
    for (int leg = 0; leg < 4; ++leg) {
        double now0, now1;
        if (!encoders(c, &now0, &now1)) return "no encoder reading";
        const double d = target0 - c.wrap.turned();
        if (std::fabs(d) < kArrived && std::fabs(enc1 - now1) < kArrived) return QString();
        const double stepDeg = std::clamp(d, -120.0, 120.0);
        const double alt = enc1 + altOff, az = std::fmod(std::fmod(now0 + stepDeg + azOff, 360.0) + 360.0, 360.0);
        const QJsonObject r = call("goto_altaz", {{"alt_deg", alt}, {"az_deg", az}, {"wait", false}}, 15000);
        if (!r["ok"].toBool()) return "goto_altaz: " + r["error"].toString();
        QElapsedTimer t; t.start(); bool started = false;
        while (t.elapsed() < 150000) {
            sleepMs(400);
            double a, b; encoders(c, &a, &b);                           // keeps the cable count through the move
            const QJsonObject cur = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
            if (!cur["IsGotoOver"].toBool()) started = true;
            if ((started || t.elapsed() > 8000) && cur["IsGotoOver"].toBool()) break;
            if (std::fabs(c.wrap.turned()) > c.wrap.limit() + 10) { halt(); return QString("the firmware's goto took the cables %1 deg from neutral: stopped").arg(c.wrap.turned(), 0, 'f', 0); }
        }
        // tracking off again (the goto leaves it on): in the fake frame the firmware does not know which way to track (its azimuth was 120 deg out on 12 Nov
        // 2026). Frames are kept short and at high ISO instead (--exposure 0.5 --iso 6400: at most ~5 px of trail); a 5 s untracked frame trails ~50 px.
        call("tracking", {{"enabled", false}}, 10000);
        sleepMs(800);
        if (std::fabs(d) <= 120) break;
    }
    return QString();
}

QString moveTo(Ctx& c, double enc0, double enc1)
{
    double now0, now1;
    if (!encoders(c, &now0, &now1)) return "no encoder reading (mount_status has no Enc0/Enc1)";
    double target0; QString why;
    if (!c.wrap.turnedFor(enc0, &target0, &why)) return why;
    if (c.cal.hasModel) {        // never aim near the Sun (in twilight it is below the horizon, but a level-base model can be degrees out)
        const Astro::AltAz to = c.cal.model.toSky(enc0, enc1); const QDateTime t = now();
        const Astro::AltAz sun = Astro::altAz(Astro::sunPosition(t), c.site, t);
        if (HostAlign::separationDeg(to.alt, to.az, sun.alt, sun.az) < 30) return QString("refusing to aim within 30 deg of the Sun (alt %1 az %2)").arg(to.alt, 0, 'f', 0).arg(to.az, 0, 'f', 0);
    }
    // Moves are alt/az gotos (GotoAltAzm until 2026-11-30, GotoRaDec of the same position since) (within 0.001 deg on the encoders, 12 Nov 2026), checked against the encoders and repeated once if more than kArrived out. The timed
    // rate ladder below is kept in reserve: it runs only if the goto fails or misses twice, or with ORIGIN_HOSTALIGN_RATE_MOVES=1.
    if (qEnvironmentVariable("ORIGIN_HOSTALIGN_RATE_MOVES") != "1") {
        QString g;
        for (int tryNo = 0; tryNo < 2; ++tryNo) {
            g = firmwareGoto(c, target0, enc1);
            if (!g.isEmpty()) break;
            if (!encoders(c, &now0, &now1)) { g = "no encoder reading after an alt/az goto"; break; }
            // the exact position is the plate solve's (each calibration point, and --centre for gotos): the encoders need only show that the goto arrived
            const double m0 = std::fabs(target0 - c.wrap.turned()), m1 = std::fabs(enc1 - now1);
            if (m0 < kArrived && m1 < kArrived) return QString();
            g = QString("the alt/az goto ended %1 / %2 deg from the target").arg(target0 - c.wrap.turned(), 0, 'f', 3).arg(enc1 - now1, 0, 'f', 3);
        }
        note({{"hostalign", "alt/az goto did not arrive; finishing by rates (reserve)"}, {"why", g}});
    }
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (!encoders(c, &now0, &now1)) return "lost the encoder reading during a move";
        int altRate = 0, azRate = 0; double altS = 0, azS = 0;
        const bool moveAlt = step(enc1 - now1, &altRate, &altS), moveAz = step(target0 - c.wrap.turned(), &azRate, &azS);
        if (!moveAlt && !moveAz) return QString();
        if (moveAz && !c.wrap.canMove(azRate)) return QString("azimuth is %1 deg from cable-neutral: not turning further").arg(c.wrap.turned(), 0, 'f', 0);
        QElapsedTimer t; t.start();
        if (!call("slew_rates", {{"alt", altRate}, {"azm", azRate}}, 8000)["ok"].toBool()) { halt(); return "the mount refused a Slew"; }
        qint64 lastRead = 0;
        while (altRate != 0 || azRate != 0) {
            sleepMs(50);
            const double s = t.elapsed() / 1000.0;
            if (azRate != 0 && t.elapsed() - lastRead > 700) { double a, b; encoders(c, &a, &b); lastRead = t.elapsed(); }     // keep the cable count
            const bool stopAlt = altRate != 0 && s >= altS;
            const bool stopAz = azRate != 0 && (s >= azS || c.wrap.turned() * (azRate > 0 ? 1 : -1) > c.wrap.limit());
            if (stopAlt || stopAz) {
                if (stopAlt) altRate = 0;
                if (stopAz) azRate = 0;
                call("slew_rates", {{"alt", altRate}, {"azm", azRate}}, 8000);
            }
            if (t.elapsed() > 180000) break;
        }
        halt();
        sleepMs(1200);       // settle, and let the status catch up
    }
    encoders(c, &now0, &now1);
    return QString("the mount did not reach azimuth %1 / altitude %2 from cable-neutral (it is at %3 / %4)")
        .arg(target0, 0, 'f', 2).arg(enc1, 0, 'f', 2).arg(c.wrap.turned(), 0, 'f', 2).arg(now1, 0, 'f', 2);
}

// A frame here, plate-solved: the encoders at mid-exposure against the solved apparent alt/az then. The encoders are read just before and just after the
// frame and interpolated: the firmware may still be tracking (if EnableTracking was refused), and the solve takes some seconds after the exposure.
QJsonObject measure(Ctx& c, double exposure, int iso, HostAlign::Point* out, double* raDeg = nullptr, double* decDeg = nullptr)
{
    double a0, a1, e0, e1;
    if (!encoders(c, &a0, &a1)) return failure("no encoder reading");
    const QDateTime ta = HA::now(), t0 = ta;
    const QJsonObject s = call("solve", {{"exposure", exposure}, {"iso", iso}, {"binning", 1}, {"snapshot_timeout", int(exposure) + 60}}, int(exposure * 1000) + 240000);
    if (!encoders(c, &e0, &e1)) return failure("no encoder reading");
    const QDateTime tb = HA::now();
    if (!s["solved"].toBool()) { QJsonObject r = failure("no solve: " + s["error"].toString()); r["enc0"] = e0; r["enc1"] = e1; return r; }
    const QDateTime mid = t0.addMSecs(qint64(exposure * 500) + 1500);      // the snapshot starts a second or two after the request
    const double span = ta.msecsTo(tb), f = span > 0 ? std::clamp(ta.msecsTo(mid) / span, 0.0, 1.0) : 1.0;
    const double d0 = HostAlign::wrap180(e0 - a0), d1 = HostAlign::wrap180(e1 - a1);
    e0 = HostAlign::wrap180(a0 + f * d0); e1 = HostAlign::wrap180(a1 + f * d1);
    const double ra = s["ra_deg"].toDouble(), dec = s["dec_deg"].toDouble();
    const Astro::AltAz h = HostAlign::toHorizon(ra, dec, mid, c.site, true, c.pressure, c.tempC);
    *out = {e0, e1, h.alt, h.az, mid};
    if (raDeg) *raDeg = ra;
    if (decDeg) *decDeg = dec;
    return {{"ok", true}, {"enc0", e0}, {"enc1", e1}, {"alt", h.alt}, {"az", h.az}, {"ra_deg", ra}, {"dec_deg", dec}};
}

QString ensureFirmwareReady(const Astro::Site& site)
{
    const QJsonObject tc = call("status", {{"fresh", true}}, 10000)["last"].toObject()["TaskController/GetStatus"].toObject();
    if (tc["IsReady"].toBool()) return QString();
    note({{"hostalign", "fake initialisation, so that the firmware takes alt/az gotos and tracks"}});
    const QJsonObject r = call("initialize", {{"fake", true}, {"lat_deg", site.latDeg}, {"lon_deg", site.lonDeg}, {"wait", true}, {"timeout", 180}}, 240000);
    if (!r["ok"].toBool() && r["outcome"].toString() != "succeeded") return "fake initialisation failed: " + (r["summary"].toString().isEmpty() ? r["error"].toString() : r["summary"].toString());
    // the initialisation leaves the mount tracking (18.6"/s in azimuth, 12 Nov 2026): off at once, so nothing moves that the host did not ask for
    const QJsonObject off = call("tracking", {{"enabled", false}}, 10000);
    note({{"hostalign", off["ok"].toBool() ? "tracking switched off after the fake initialisation" : "could not switch tracking off after the fake initialisation"}, {"result", off}});
    return QString();
}

// aim at a J2000 position: where it will be on arrival, then a short second move to where it is by then (the mount does not track during rate moves)
QString gotoRaDec(Ctx& c, double raDeg, double decDeg, double minAlt, double maxAlt)
{
    double n0, n1; if (!encoders(c, &n0, &n1)) return "no encoder reading";
    Astro::AltAz h = HostAlign::toHorizon(raDeg, decDeg, HA::now(), c.site, true, c.pressure, c.tempC);
    if (h.alt < minAlt) return QString("the target is at %1 deg: below %2").arg(h.alt, 0, 'f', 1).arg(minAlt, 0, 'f', 0);
    if (h.alt > maxAlt) return QString("the target is at %1 deg: above %2 (near the zenith an alt-az mount's azimuth races)").arg(h.alt, 0, 'f', 1).arg(maxAlt, 0, 'f', 0);
    double e0, e1; c.cal.aim(h.alt, h.az, &e0, &e1);
    double t0; QString why; if (!c.wrap.turnedFor(e0, &t0, &why)) return why;
    const double longer = std::max(std::fabs(t0 - c.wrap.turned()), std::fabs(e1 - n1));
    for (double lead : {longer > 0.05 ? longer / 4.0 + 6 : 0.0, 3.0}) {
        h = HostAlign::toHorizon(raDeg, decDeg, HA::now().addMSecs(qint64(lead * 1000)), c.site, true, c.pressure, c.tempC);
        c.cal.aim(h.alt, h.az, &e0, &e1);
        const QString bad = moveTo(c, e0, e1); if (!bad.isEmpty()) return bad;
    }
    return QString();
}

QJsonObject modelJson(const Ctx& c)
{
    QJsonObject o{{"points", int(c.cal.pts.size())}, {"cable_turned_deg", c.wrap.turned()}, {"cable_neutral_known", c.wrap.hasNeutral()}};
    if (c.cal.hasModel) o["model"] = c.cal.model.toJson();
    return o;
}

// the HFR (px) at the focuser's current position: median of `frames` frames, -1 if no stars
// Rewrite a raw snapshot's RA/DEC header cards (the firmware's, which in a fake-initialised frame can be tens of degrees out) with the host model's pointing.
// The firmware's values are kept as FW_RA/FW_DEC, and the model's alt/az as PM_ALT/PM_AZ, in spare cards after END within the header's last 2880-byte block.
bool rewritePointing(const QString& path, double raDeg, double decDeg, double alt, double az)
{
    QFile f(path); if (!f.open(QIODevice::ReadWrite)) return false;
    QByteArray h = f.read(2880 * 8);
    auto card = [](const QByteArray& key, const QString& val, const QString& comment) {
        QByteArray c = key.leftJustified(8, ' ') + "= " + val.rightJustified(20).toLatin1() + " / " + comment.toLatin1();
        return c.leftJustified(80, ' ', true);
    };
    int endAt = -1; QByteArray fwRa, fwDec;
    for (int i = 0; i + 80 <= h.size(); i += 80) {
        const QByteArray k = h.mid(i, 8);
        if (k == "RA      ") { fwRa = h.mid(i + 10, 20).trimmed(); h.replace(i, 80, card("RA", QString::number(raDeg, 'f', 6), "host pointing model (hostalign), J2000 deg")); }
        else if (k == "DEC     ") { fwDec = h.mid(i + 10, 20).trimmed(); h.replace(i, 80, card("DEC", QString::number(decDeg, 'f', 6), "host pointing model (hostalign), J2000 deg")); }
        else if (k == "END     ") { endAt = i; break; }
    }
    if (endAt < 0) return false;
    QList<QByteArray> extra;
    if (!fwRa.isEmpty()) extra.append(card("FW_RA", QString::fromLatin1(fwRa), "the firmware's RA (fake-initialised frame)"));
    if (!fwDec.isEmpty()) extra.append(card("FW_DEC", QString::fromLatin1(fwDec), "the firmware's Dec"));
    extra.append(card("PM_ALT", QString::number(alt, 'f', 4), "host model apparent altitude, deg"));
    extra.append(card("PM_AZ", QString::number(az, 'f', 4), "host model azimuth, deg"));
    const int blockEnd = (endAt / 2880 + 1) * 2880;
    if (endAt + 80 * (extra.size() + 1) <= blockEnd) {
        int at = endAt; for (const QByteArray& c : extra) { h.replace(at, 80, c); at += 80; }
        h.replace(at, 80, QByteArray("END").leftJustified(80, ' '));
    }
    f.seek(0); f.write(h.left(blockEnd));
    return true;
}

// Focus vs temperature: best focus rises ~8.6 steps per deg C of ambient (98 firmware autofocus results over 13 nights, rms 25 steps; memory 2026-10-28).
// focus_temperature.json in the state dir keeps each host focus result {position, ambient_c, utc}; the prediction is the newest result moved by the slope.
// Before calibrating (frames in twilight are too few-starred for a sweep) the focuser is set from it, so the alignment frames are sharp.
const double kFocusStepsPerC = 8.6;
double ambientNow() { const QJsonValue v = call("status", {{"fresh", true}}, 10000)["ambient_c"]; return v.isDouble() ? v.toDouble() : std::nan(""); }
QString focusTableFile() { return stateDir() + "/focus_temperature.json"; }
void recordFocus(int position, double ambient, double hfr)
{
    QFile f(focusTableFile()); QJsonObject o; if (f.open(QIODevice::ReadOnly)) { o = QJsonDocument::fromJson(f.readAll()).object(); f.close(); }
    QJsonArray pts = o["points"].toArray();
    pts.append(QJsonObject{{"position", position}, {"ambient_c", std::isnan(ambient) ? QJsonValue() : QJsonValue(ambient)}, {"hfr_px", hfr}, {"utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}});
    o["points"] = pts; o["steps_per_c"] = kFocusStepsPerC;
    if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(o).toJson());
}
// predicted best focus now, or -1 (no table, or no temperature)
int predictFocus(double ambient, QJsonObject* why)
{
    QFile f(focusTableFile()); if (!f.open(QIODevice::ReadOnly) || std::isnan(ambient)) return -1;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    const QJsonArray pts = o["points"].toArray();
    for (int i = pts.size() - 1; i >= 0; --i) {
        const QJsonObject q = pts[i].toObject();
        if (!q["ambient_c"].isDouble()) continue;
        const double slope = o["steps_per_c"].toDouble(kFocusStepsPerC);
        const int pred = int(std::lround(q["position"].toDouble() + slope * (ambient - q["ambient_c"].toDouble())));
        if (why) *why = QJsonObject{{"from_position", q["position"]}, {"from_ambient_c", q["ambient_c"]}, {"from_utc", q["utc"]}, {"ambient_c", ambient}, {"steps_per_c", slope}, {"predicted", pred}};
        return pred;
    }
    return -1;
}

double hfrHere(double exposure, int iso, int frames, const QString& dir, int* stars, double* spread = nullptr)
{
    QList<double> h, sp; int st = 0;
    for (int f = 0; f < frames; ++f) {
        const QJsonObject sn = call("snapshot", {{"dir", dir}, {"exposure", exposure}, {"iso", iso}, {"binning", 1}}, int(exposure * 1000) + 60000);
        if (!sn["ok"].toBool()) continue;
        QFile file(sn["path"].toString());
        if (!file.open(QIODevice::ReadOnly)) continue;
        const FocusResult fr = evaluateFocus(file.readAll());
        if (fr.valid && fr.stars >= 5) { h.append(fr.hfrPx); sp.append(fr.hfrSpreadPx); st += fr.stars; }
    }
    if (h.isEmpty()) return -1;
    std::sort(h.begin(), h.end()); std::sort(sp.begin(), sp.end());
    if (stars) *stars = st / int(h.size());
    if (spread) *spread = sp[sp.size() / 2];                  // the scatter of the stars' radii: NINA's error bar for the point
    return h[h.size() / 2];
}

} // namespace HA

QJsonObject cmdHostAlign(const Parsed& p, const Cmd& c)
{
    const QString action = str(p, "action", "status");
    HA::Ctx x{Astro::Site{num(p, c, "lat"), num(p, c, "lon")}, HA::stateDir(), HostAlign::CordWrap(HA::stateDir() + "/cordwrap.json"), {}};
    { QFile f(x.calPath()); if (f.open(QIODevice::ReadOnly)) x.cal = HostAlign::Calibration::fromJson(QJsonDocument::fromJson(f.readAll()).object()); }
    if (action == "reset") { x.cal.clear(); x.save(); return {{"ok", true}, {"note", "points and model dropped; the next calibrate starts from one plate solve"}, {"file", x.calPath()}}; }

    const QJsonObject st = call("status", {}, 10000);
    if (!st["connected"].toBool()) return failure("the daemon is not connected to the telescope");
    const QString host = st["host"].toString();
    x.loopback = host == "127.0.0.1" || host == "localhost" || host == "::1";
    HA::g_loopback = x.loopback;
    if (x.loopback && qEnvironmentVariableIsSet("ORIGIN_SIM_TIME_OFFSET_S")) note({{"hostalign", "simulator clock: " + HA::now().toString(Qt::ISODate)}});
    double e0 = 0, e1 = 0; QJsonObject mount;
    if (!HA::encoders(x, &e0, &e1, &mount)) return failure("mount_status has no Enc0/Enc1: this firmware does not report its encoders");
    { const QJsonObject env = call("status", {{"fresh", true}}, 10000)["last"].toObject()["Environment/GetStatus"].toObject();
      if (env.contains("AmbientTemperature")) x.tempC = env["AmbientTemperature"].toDouble(10); }

    if (action == "status") {
        QJsonObject o = HA::modelJson(x); o["ok"] = true; o["enc0"] = e0; o["enc1"] = e1; o["file"] = x.calPath();
        if (x.cal.hasModel) { const Astro::AltAz s = x.cal.model.toSky(e0, e1); o["pointing_alt"] = s.alt; o["pointing_az"] = s.az; }
        if (mount.contains("tilt_alt_deg")) o["tilt_alt_deg"] = mount["tilt_alt_deg"];
        return o;
    }
    if (action == "neutral") { x.wrap.setNeutralHere(); return {{"ok", true}, {"note", "cable-neutral set here: only do this with the cables hanging straight"}, {"enc0", e0}}; }

    // everything below moves the telescope: the slew guard holds (Sun below -12) except on the simulator (a loopback host)
    // No clock or Sun-altitude cutoff: it is dark enough when frames plate-solve (the solve's own sky-ADU test). Two Sun rules stay: the Sun below the horizon,
    // and no move aimed within 30 deg of it (moveTo), on the real telescope and the simulator alike.
    { const QDateTime t = HA::now(); const double sunAlt = Astro::altAz(Astro::sunPosition(t), x.site, t).alt;
      if (sunAlt > 0) return failure(QString("the Sun is up (%1 deg); refusing to move").arg(sunAlt, 0, 'f', 1)); }
    if (runActive()) return failure("an unattended run is in progress; it holds the telescope");
    const double exposure = num(p, c, "exposure"); const int iso = int(num(p, c, "iso"));
    // altitude ceilings: a goto starts no higher than --max-alt (75), a track follows no higher than --track-max-alt (80). ORIGIN_HOSTALIGN_NO_ALT_LIMIT=1 lifts both.
    const bool altBypass = qEnvironmentVariable("ORIGIN_HOSTALIGN_NO_ALT_LIMIT") == "1";
    const double maxAlt = altBypass ? 90 : num(p, c, "max-alt"), trackMaxAlt = altBypass ? 90 : trackMaxAlt;
    if (altBypass) note({{"hostalign", "ORIGIN_HOSTALIGN_NO_ALT_LIMIT=1: no altitude ceiling for gotos and tracks"}});

    if (action == "focus") {
        // host V-curve as PI.N.S. (NINA's autofocus with the Origin focuser): --focus-steps either side of the start at --focus-step, climbing (the firmware takes
        // up backlash on downward moves), NINA's hyperbolic and quadratic fits with each point weighted by its stars' HFR scatter; the hyperbola's vertex is used
        const int stepSz = int(num(p, c, "focus-step")), n = int(num(p, c, "focus-steps")), frames = int(num(p, c, "frames"));
        const QString dir = QDir::tempPath() + "/hostalign_focus"; QDir().mkpath(dir);
        // a fake-initialised mount tracks the wrong way: tracking off, short frames at high ISO (default 0.5 s, ISO 6400). A truly initialised one keeps tracking.
        {
            const QJsonObject tcs = call("status", {{"fresh", true}}, 10000)["last"].toObject()["TaskController/GetStatus"].toObject();
            const bool fake = tcs["IsFakeInitialized"].toBool() || !tcs["IsReady"].toBool();
            if (fake) { if (const QJsonObject tr = call("tracking", {{"enabled", false}}, 10000); !tr["ok"].toBool()) note({{"hostalign", "could not switch tracking off for the focus sweep"}, {"result", tr}}); }
            else note({{"hostalign", "the firmware is initialised: tracking left on for the focus sweep"}});
        }
        const QJsonObject fs = call("focuser_status", {}, 15000);
        if (!fs["ok"].toBool()) return fs;
        const int start = fs["focuser"].toObject()["Position"].toInt();
        QList<double> pos, hfr, err; QJsonArray rows;
        auto measureAt = [&](int at) {
            const QJsonObject mv = call("focuser_move", {{"position", at}, {"max_step", 6 * stepSz * n + 1000}}, 120000);
            if (!mv["ok"].toBool()) { rows.append(QJsonObject{{"position", at}, {"error", mv["error"]}}); return false; }
            int stars = 0; double sp = 0; const double h = HA::hfrHere(exposure, iso, frames, dir, &stars, &sp);
            QJsonObject e{{"position", at}, {"stars", stars}};
            if (h > 0) { e["hfr_px"] = std::round(h * 1000) / 1000; e["hfr_spread_px"] = std::round(sp * 1000) / 1000; pos.append(at); hfr.append(h); err.append(sp); } else e["note"] = "too few stars";
            rows.append(e); note(e); return true;
        };
        for (int i = -n; i <= n; ++i) if (!measureAt(start + i * stepSz)) break;
        HostAlign::FocusFit fit = HostAlign::fitFocusNina(pos, hfr, err);
        for (int ext = 0; ext < 2 && !fit.ok && fit.edge != 0; ++ext) {        // the vertex is off one end: carry on that way
            const int from = int(fit.edge > 0 ? *std::max_element(pos.begin(), pos.end()) : *std::min_element(pos.begin(), pos.end()));
            note({{"hostfocus", fit.why}, {"extending", fit.edge > 0 ? "up" : "down"}});
            for (int i = 1; i <= n; ++i) if (!measureAt(from + fit.edge * i * stepSz)) break;
            fit = HostAlign::fitFocusNina(pos, hfr, err);
        }
        QJsonObject out{{"start", start}, {"results", rows}, {"unit", "HFR in full-resolution sensor pixels"}};
        {   // the curve and both trendlines, for a graph like PI.N.S.'s (measured points, quadratic and hyperbolic trendlines and minima)
            QJsonArray curve;
            for (int i = 0; i < pos.size(); ++i) curve.append(QJsonObject{{"position", pos[i]}, {"hfr", hfr[i]}, {"err", err[i]},
                {"quadratic", fit.quadA * pos[i] * pos[i] + fit.quadB * pos[i] + fit.quadC}, {"hyperbolic", fit.hypB != 0 ? HostAlign::hyperbolaHfr(pos[i], fit.hypA, fit.hypB, fit.hypP) : 0.0}});
            out["curve"] = curve;
            out["quadratic"] = QJsonObject{{"min_position", fit.quadBest}, {"min_hfr", fit.quadMin}, {"r2", fit.quadR2}};
            out["hyperbolic"] = QJsonObject{{"min_position", fit.hypP}, {"min_hfr", fit.hypA}, {"b", fit.hypB}, {"r2", fit.hypR2}};
            QFile cf(dir + "/last_focus_curve.json"); if (cf.open(QIODevice::WriteOnly)) cf.write(QJsonDocument(out).toJson());
        }
        if (!fit.ok) { call("focuser_move", {{"position", start}, {"max_step", 10 * stepSz * n + 1000}}, 120000); out["ok"] = false; out["error"] = "no focus found: " + fit.why + "; focuser back at the start"; return out; }
        const int best = int(std::lround(fit.best));
        call("focuser_move", {{"position", best - 2 * stepSz}, {"max_step", 10 * stepSz * n + 1000}}, 120000);      // arrive climbing, as the curve was measured
        const QJsonObject mv = call("focuser_move", {{"position", best}, {"max_step", 10 * stepSz * n + 1000}}, 120000);
        int stars = 0; const double check = HA::hfrHere(exposure, iso, frames, dir, &stars);
        out["ok"] = mv["ok"].toBool();
        out["fit"] = QJsonObject{{"best", fit.best}, {"min_hfr_px", fit.minHfr}, {"slope_px_per_step", fit.slope}, {"rms_px", fit.rms}, {"r2", fit.r2}, {"points", int(pos.size())}};
        out["best"] = best; out["hfr_at_best_px"] = check; out["stars_at_best"] = stars;
        if (mv["ok"].toBool()) { const double amb = HA::ambientNow(); HA::recordFocus(best, amb, check); out["ambient_c"] = std::isnan(amb) ? QJsonValue() : QJsonValue(amb); out["recorded_in"] = HA::focusTableFile(); }
        return out;
    }

    // calibrate, goto and focus need no firmware alignment: positions come from plate solves. Moves are alt/az gotos, which fake-initialises the firmware on
    // first use (firmwareGoto); a track needs it too, because TargetTrack paths are in its frame
    if (action == "track") { if (const QString bad = HA::ensureFirmwareReady(x.site); !bad.isEmpty()) return failure(bad); }
    if (!HA::encoders(x, &e0, &e1, &mount)) return failure("no encoder reading");
    // Firmware tracking: an initialisation (real or fake) or a goto leaves it on (18.6"/s in azimuth, 12 Nov 2026); Mount/EnableTracking {"Value": bool} sets it
    // (StopTracking, a zero Slew and rate moves do not stop it). In the fake frame it tracks the wrong way, so it is kept off and frames are short at high ISO;
    // measure() still interpolates the encoders to mid-exposure. Tracks hand the firmware the model's own path (TrackMovingTarget).
    if ((action == "calibrate" || action == "goto" || action == "focus") && mount["IsTracking"].toBool() && !mount["IsTrackingMovingTarget"].toBool()) {
        const QJsonObject r = call("tracking", {{"enabled", false}}, 10000);
        note({{"hostalign", r["ok"].toBool() ? "firmware tracking stopped" : "could not stop the firmware's tracking; encoders interpolated to mid-exposure"}, {"result", r}});
        ::sleepMs(500);
        if (!HA::encoders(x, &e0, &e1, &mount)) return failure("no encoder reading");
    }

    if (action == "calibrate") {
        // focus first: alignment frames must be sharp. From the focus-vs-temperature table (no stars needed, so it works in twilight); else the focuser stays
        // where it is and the log says so (run hostalign focus once it is dark, which also adds to the table)
        if (!p.v.contains("no-focus-preset")) {
            QJsonObject why; const int pred = HA::predictFocus(HA::ambientNow(), &why);
            const int cur = call("focuser_status", {}, 15000)["focuser"].toObject()["Position"].toInt();
            if (pred > 0 && std::abs(pred - cur) > 10) {
                const QJsonObject mv = call("focuser_move", {{"position", pred}, {"max_step", 1500}}, 120000);
                why["from"] = cur; why["moved"] = mv["ok"].toBool(); note({{"hostalign", "focuser set from the focus-vs-temperature table before aligning"}, {"focus", why}});
            } else note({{"hostalign", pred > 0 ? "focus already where the temperature table puts it" : "no focus-vs-temperature entry (or no ambient reading): focuser left as it is"}, {"focus", why}, {"position", cur}});
        }
        QJsonArray log;
        // a first point here: the tube raised over the trees first if the tilt sensor says it is low
        if (!x.cal.hasModel) {
            const double tilt = mount["tilt_alt_deg"].toDouble(45);
            if (tilt < 35) { const QString bad = HA::moveTo(x, e0, e1 + (45 - tilt)); if (!bad.isEmpty()) return failure("raising the tube: " + bad); }
            HostAlign::Point pt; bool got = false;
            // --wait: while the sky is too bright to solve (twilight), try again here every minute: the calibration starts as soon as a frame solves
            const QDateTime waitUntil = HA::now().addSecs(qint64(num(p, c, "wait") * 60));
            for (int tryNo = 0; tryNo < 3 && !got; ++tryNo) {
                const QJsonObject m = HA::measure(x, exposure, iso, &pt);
                log.append(m); note({{"hostalign", "first point"}, {"result", m}});
                if (m["ok"].toBool()) { x.cal.refine(pt); got = true; break; }
                if (m["error"].toString().contains("not worth solving") && HA::now() < waitUntil) {
                    note({{"hostalign", "sky not yet dark enough to solve; trying again in a minute"}, {"until", waitUntil.toString(Qt::ISODate)}});
                    sleepMs(60000); --tryNo; continue;
                }
                // no solve: turn 60 deg (toward neutral) and try again
                double a, b; HA::encoders(x, &a, &b);
                const QString bad = HA::moveTo(x, HostAlign::wrap180(a + (x.wrap.turned() > 0 ? -60 : 60)), b);
                if (!bad.isEmpty()) return failure(bad);
            }
            if (!got) return QJsonObject{{"ok", false}, {"error", "no plate solve at three places: cloud, or no stars"}, {"log", log}};
            x.save();
        }
        // points on a golden spiral, visited in order of cable count: one sweep within the limit, each solve refitting the model so the next is aimed better
        struct Plan { Astro::AltAz s; double turned; };
        QList<Plan> plan;
        // only the unobstructed sky: points under the horizon profile (trees, fences, houses; tools/horizon.json, --horizon) plus 3 deg are left out, and the
        // spiral is made denser until --points of them remain
        const QString hfile = p.v.contains("horizon") ? str(p, "horizon") : Planner::defaultHorizonFile();
        const int want = int(num(p, c, "points"));
        QList<Astro::AltAz> clear;
        for (int n = want; n <= 4 * want && clear.size() < want; ++n) {
            clear.clear();
            for (const Astro::AltAz& s : HostAlign::goldenSpiral(n, num(p, c, "point-min-alt"), num(p, c, "point-max-alt")))
                if (s.alt >= horizonMinAlt(hfile, s.az, 0) + 3) clear.append(s);
        }
        note({{"hostalign", QString("%1 unobstructed points (horizon %2)").arg(clear.size()).arg(hfile)}});
        for (const Astro::AltAz& s : clear) {
            double a, b, t; x.cal.aim(s.alt, s.az, &a, &b);
            if (x.wrap.turnedFor(a, &t)) plan.append({s, t});
        }
        std::sort(plan.begin(), plan.end(), [](const Plan& a, const Plan& b) { return a.turned < b.turned; });
        if (!plan.isEmpty() && std::fabs(plan.last().turned - x.wrap.turned()) < std::fabs(plan.first().turned - x.wrap.turned())) std::reverse(plan.begin(), plan.end());
        int solved = 0, missed = 0;
        for (const Plan& pl : plan) {
            double a, b; x.cal.aim(pl.s.alt, pl.s.az, &a, &b);
            const QString bad = HA::moveTo(x, a, b);
            if (!bad.isEmpty()) { log.append(QJsonObject{{"alt", pl.s.alt}, {"az", pl.s.az}, {"error", bad}}); ++missed; continue; }
            HostAlign::Point pt;
            const QJsonObject m = HA::measure(x, exposure, iso, &pt);
            QJsonObject e{{"aimed_alt", pl.s.alt}, {"aimed_az", pl.s.az}};
            if (m["ok"].toBool()) {
                const double err = x.cal.refine(pt);
                e["solved_alt"] = pt.alt; e["solved_az"] = pt.az; e["aim_error_arcmin"] = err; e["rejected"] = err == -2;
                if (err != -2) ++solved;
                x.save();
            } else { e["error"] = m["error"]; ++missed; }
            log.append(e); note(e);
        }
        QJsonObject out = HA::modelJson(x); out["ok"] = x.cal.pts.size() >= 3; out["solved"] = solved; out["missed"] = missed; out["log"] = log; out["file"] = x.calPath();
        if (x.cal.pts.size() < 3) out["error"] = "fewer than three points solved: the model is a level-base one from the newest";
        return out;
    }

    if (!x.cal.hasModel) return failure("no pointing model: run 'hostalign calibrate' first");

    // a target: --object (an asteroid or comet from DATA/spk: its path, topocentric J2000), --name (the catalogue) or --ra-hours/--dec-deg (J2000)
    double raDeg = 0, decDeg = 0; QString label, object;
    // where the target is at a time (J2000, deg): fixed for a star or galaxy, the ephemeris for a moving object
    auto at = [&](const QDateTime& t, double* ra, double* dec) {
        if (!object.isEmpty()) { Astro::BodyView b; if (Astro::bodyPosition(object, x.site, t, &b)) { *ra = b.eq.raHours * 15.0; *dec = b.eq.decDeg; return; } }
        *ra = raDeg; *dec = decDeg;
    };
    if (p.v.contains("object")) {
        if (!Ephemeris::available()) return failure("SPICE is not active: " + Ephemeris::description());
        const QStringList known = loadSpkBodies();
        object = str(p, "object").toLower(); label = object;
        Astro::BodyView b;
        if (!Astro::bodyPosition(object, x.site, HA::now(), &b)) return failure("unknown object " + object + " (fetch its SPK first: tools/fetch_spk.py; loaded: " + known.join(", ") + ")");
        raDeg = b.eq.raHours * 15.0; decDeg = b.eq.decDeg;
    } else if (p.v.contains("ra-hours") && p.v.contains("dec-deg")) { raDeg = num(p, c, "ra-hours") * 15.0; decDeg = num(p, c, "dec-deg"); label = "coordinates"; }
    else if (p.v.contains("name")) {
        Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone); o.weather.clear();
        const QJsonObject t = Planner::findTarget(o, str(p, "name"));
        if (!t["ok"].toBool()) return t;
        raDeg = t["ra_hours"].toDouble() * 15.0; decDeg = t["dec_deg"].toDouble(); label = t["key"].toString();
    } else return failure("give --name or --ra-hours and --dec-deg");

    if (action == "goto" || action == "track") {
        QJsonArray tries;
        double errArcmin = -1;
        for (int round = 0; round < (p.v.contains("centre") ? 3 : 1); ++round) {
            double gra, gdec; at(HA::now().addSecs(30), &gra, &gdec);      // a moving object: where it will be about when the move ends
            if (const QString bad = HA::gotoRaDec(x, gra, gdec, num(p, c, "min-alt"), maxAlt); !bad.isEmpty()) return failure(bad);
            HostAlign::Point pt; double sra, sdec;
            const QDateTime shot = HA::now().addMSecs(qint64(exposure * 500) + 1500);
            const QJsonObject m = HA::measure(x, exposure, iso, &pt, &sra, &sdec);
            if (!m["ok"].toBool()) { tries.append(m); break; }
            double tra, tdec; at(shot, &tra, &tdec);
            const double sky = Astro::separationDeg({sra / 15.0, sdec}, {tra / 15.0, tdec}) * 60.0;     // where the frame is, from the target then
            const double modelErr = x.cal.refine(pt);
            x.save();
            tries.append(QJsonObject{{"round", round + 1}, {"off_target_arcmin", sky}, {"model_error_arcmin", modelErr}});
            note(tries.last().toObject());
            errArcmin = sky;
            if (sky < num(p, c, "centre-within")) break;      // the Origin does not claim arcminute pointing: a few arcminutes on a 50x34 arcmin field is centred
        }
        QJsonObject out{{"ok", errArcmin >= 0}, {"target", label}, {"ra_deg", raDeg}, {"dec_deg", decDeg}, {"off_target_arcmin", errArcmin}, {"rounds", tries}};
        out["model"] = HA::modelJson(x);
        if (action == "goto") return out;

        // the track: for each time, the model's encoders for the target, plus the firmware's offsets now (its frame = encoders + constants), as its J2000
        const QJsonObject mnow = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
        if (!mnow.contains("Alt") || !mnow.contains("Azm")) return failure("the firmware reports no Alt/Azm: not initialised, so it cannot take a track");
        const double altOff = (mnow["Alt"].toDouble() - mnow["Enc1"].toDouble()) * 180.0 / M_PI, azOff = (mnow["Azm"].toDouble() - mnow["Enc0"].toDouble()) * 180.0 / M_PI;
        const double minutes = num(p, c, "minutes"), stepS = num(p, c, "track-step");
        QJsonArray track; double turned = 0; bool first = true; QString endNote;
        const QDateTime t0 = HA::now().addSecs(3);
        for (double s = 0; s <= minutes * 60.0 + 1e-6; s += stepS) {
            const QDateTime when = t0.addMSecs(qint64(s * 1000));
            double tra, tdec; at(when, &tra, &tdec);
            const Astro::AltAz h = HostAlign::toHorizon(tra, tdec, when, x.site, true, x.pressure, x.tempC);
            // once locked on, a track may follow the target higher than a goto may start (--track-max-alt), never past it
            if (h.alt > trackMaxAlt || h.alt < num(p, c, "min-alt")) {
                endNote = QString("the track ends after %1 min: the target reaches %2 deg altitude (limits %3-%4)").arg(s / 60.0, 0, 'f', 0).arg(h.alt, 0, 'f', 0).arg(num(p, c, "min-alt"), 0, 'f', 0).arg(trackMaxAlt, 0, 'f', 0);
                break;
            }
            double a, b; x.cal.aim(h.alt, h.az, &a, &b);
            if (first) { if (!x.wrap.turnedFor(a, &turned)) return failure("the track starts beyond the cable limit"); first = false; }
            else turned = x.wrap.turnedNear(a, turned);
            if (std::fabs(turned) > x.wrap.limit() + HostAlign::CordWrap::TrackOverrun) { endNote = QString("the track ends after %1 min, at the cable limit plus %2 deg").arg(s / 60.0, 0, 'f', 0).arg(HostAlign::CordWrap::TrackOverrun); break; }
            double fra, fdec;      // the firmware's frame: geometric (no refraction), J2000
            HostAlign::toJ2000(b + altOff, HostAlign::norm360(a + azOff), when, x.site, false, &fra, &fdec);
            track.append(QJsonObject{{"ra_hours", fra / 15.0}, {"dec_deg", fdec}, {"jd", Astro::julianDate(when)}});
        }
        if (track.size() < 2) { out["ok"] = false; out["error"] = "no track to send: " + endNote; return out; }
        const QJsonObject tr = call("track_moving", {{"track", track}}, 20000);
        out["track"] = QJsonObject{{"points", track.size()}, {"step_s", stepS}, {"minutes", minutes}, {"ack_ok", tr["ok"]}, {"error", tr["error"]}, {"alt_offset", altOff}, {"az_offset", azOff}};
        if (!endNote.isEmpty()) out["track_note"] = endNote;
        if (!tr["ok"].toBool()) { out["ok"] = false; out["error"] = "TrackMovingTarget refused: " + tr["error"].toString(); return out; }
        // --capture: frames for the whole track (or --capture-minutes), saved with their times and the target's predicted place; every --check seconds the
        // latest frame is plate-solved and scored against the target. Short frames at high ISO: a moving object trails (0.37"/s is 2.5 px in 10 s).
        if (p.v.contains("capture")) {
            const double fexp = num(p, c, "frame-exposure"); const int fiso = int(num(p, c, "frame-iso")); const int chk = int(num(p, c, "check"));
            const QString stamp = HA::now().toString("yyyyMMdd_HHmmss");
            const QString dir = originDataDir() + "/hostalign/" + QString(label).replace(QRegularExpression("[^A-Za-z0-9]+"), "_") + "_" + stamp;
            QDir().mkpath(dir);
            QFile flog(dir + "/frames.jsonl"); flog.open(QIODevice::Append);
            const double capMin = p.v.contains("capture-minutes") ? num(p, c, "capture-minutes") : minutes;
            const QDateTime end = HA::now().addSecs(qint64(capMin * 60));
            QDateTime lastCheck = HA::now(); int frames = 0, solved = 0; QJsonArray checks; double worst = 0;
            while (HA::now() < end) {
                double ea0 = 0, ea1 = 0, eb0 = 0, eb1 = 0;
                const bool encA = HA::encoders(x, &ea0, &ea1);
                const QDateTime t0 = HA::now();
                const QJsonObject sn = call("snapshot", {{"dir", dir}, {"exposure", fexp}, {"iso", fiso}, {"binning", 1}}, int(fexp * 1000) + 90000);
                const QDateTime t1 = HA::now();
                const bool encB = HA::encoders(x, &eb0, &eb1);
                if (!sn["ok"].toBool()) { note({{"capture", "snapshot failed"}, {"error", sn["error"]}}); sleepMs(2000); continue; }
                ++frames;
                const QDateTime mid = t0.addMSecs(t0.msecsTo(t1) / 2);
                double tra, tdec; at(mid, &tra, &tdec);
                QJsonObject fr{{"file", sn["path"]}, {"requested_utc", t0.toString(Qt::ISODateWithMs)}, {"returned_utc", t1.toString(Qt::ISODateWithMs)},
                               {"exposure", fexp}, {"iso", fiso}, {"target_ra_deg", tra}, {"target_dec_deg", tdec}};
                // the frame's pointing from the host model (encoders before and after, interpolated to mid-exposure) written into its RA/DEC header cards,
                // so that any solver can be hinted by them (the firmware's are those of its fake frame)
                if (encA && encB) {
                    const double e0 = HostAlign::wrap180(ea0 + 0.5 * HostAlign::wrap180(eb0 - ea0)), e1 = HostAlign::wrap180(ea1 + 0.5 * HostAlign::wrap180(eb1 - ea1));
                    const Astro::AltAz sky = x.cal.model.toSky(e0, e1);
                    double pra, pdec; HostAlign::toJ2000(sky.alt, sky.az, mid, x.site, true, &pra, &pdec);
                    if (HA::rewritePointing(sn["path"].toString(), pra, pdec, sky.alt, sky.az)) { fr["model_ra_deg"] = pra; fr["model_dec_deg"] = pdec; }
                }
                if (chk > 0 && lastCheck.secsTo(HA::now()) >= chk) {
                    lastCheck = HA::now();
                    const QJsonObject sv = call("solve", {{"file", sn["path"]}, {"exposure", fexp}}, 240000);
                    QJsonObject e{{"frame", frames}, {"utc", mid.toString(Qt::ISODate)}};
                    if (sv["solved"].toBool()) {
                        ++solved;
                        const double off = Astro::separationDeg({sv["ra_deg"].toDouble() / 15.0, sv["dec_deg"].toDouble()}, {tra / 15.0, tdec}) * 60.0;
                        worst = std::max(worst, off);
                        e["off_target_arcmin"] = off; fr["off_target_arcmin"] = off; fr["solved_ra_deg"] = sv["ra_deg"]; fr["solved_dec_deg"] = sv["dec_deg"];
                        if (!object.isEmpty()) e["object_moved_arcmin"] = Astro::separationDeg({tra / 15.0, tdec}, {raDeg / 15.0, decDeg}) * 60.0;
                    } else e["error"] = sv["error"];
                    checks.append(e); note(e);
                }
                flog.write(QJsonDocument(fr).toJson(QJsonDocument::Compact) + "\n"); flog.flush();
            }
            out["capture"] = QJsonObject{{"dir", dir}, {"frames", frames}, {"frame_exposure", fexp}, {"frame_iso", fiso}, {"checks_solved", solved}, {"worst_off_target_arcmin", worst}};
            out["track_checks"] = checks;
            return out;
        }
        // check the track holds the target: solve after --check seconds (0: no check)
        if (const int chk = int(num(p, c, "check")); chk > 0) {
            QJsonArray checks;
            for (int k = 1; k <= int(num(p, c, "checks")); ++k) {
                sleepMs(chk * 1000);
                const QJsonObject ms = call("mount_status", {{"fresh", true}}, 15000)["mount"].toObject();
                const QDateTime shot = HA::now().addMSecs(qint64(exposure * 500) + 1500);
                const QJsonObject s = call("solve", {{"exposure", exposure}, {"iso", iso}, {"binning", 1}}, 240000);
                QJsonObject e{{"after_s", k * chk}, {"is_tracking", ms["IsTracking"]}, {"tracking_moving", ms["IsTrackingMovingTarget"]}};
                double tra, tdec; at(shot, &tra, &tdec);
                if (s["solved"].toBool()) {
                    e["off_target_arcmin"] = Astro::separationDeg({s["ra_deg"].toDouble() / 15.0, s["dec_deg"].toDouble()}, {tra / 15.0, tdec}) * 60.0;
                    if (!object.isEmpty()) e["object_moved_arcmin"] = Astro::separationDeg({tra / 15.0, tdec}, {raDeg / 15.0, decDeg}) * 60.0;   // how far it went since the start: what sidereal tracking would have lost
                }
                else e["error"] = s["error"];
                checks.append(e); note(e);
            }
            out["track_checks"] = checks;
        }
        return out;
    }
    return failure("unknown action " + action + " (status, calibrate, goto, track, focus, neutral, reset)");
}

QJsonObject cmdAutorun(const Parsed& p, const Cmd& c)
{
    g_stopForRain = p.v.contains("stop-for-rain");
    const QString off = QDir::homePath() + "/.config/origin/autorun.off";
    if (QFile::exists(off)) return {{"ok", true}, {"acted", false}, {"note", "disabled: " + off + " exists"}};
    Planner::Options o = plannerOptions(p, c); o.date = Planner::currentNightDate(o.timeZone);
    o.minQuality = p.v.contains("min-quality") ? o.minQuality : 0.2;
    QJsonObject S = Planner::schedule(o);
    if (!S["ok"].toBool()) return S;
    const QString night = S["night"].toString();
    const QDateTime now = QDateTime::currentDateTimeUtc(), darkStart = parseZ(S["dark_start"].toString()), darkEnd = parseZ(S["dark_end"].toString());
    auto idle = [&](const QString& why) { return QJsonObject{{"ok", true}, {"acted", false}, {"night", night}, {"note", why}}; };
    const double sunNow = Astro::altAz(Astro::sunPosition(now), o.site, now).alt, probeAlt = num(p, c, "probe-sun-alt");
    {   // autorun starts at --probe-sun-alt (default -7): a plate solve of the twilight sky decides whether stars can be seen, instead of a fixed -12 deg cutoff
        const QString spec = str(p, "start-after", "dusk");
        const QString early = spec == "dusk" ? (sunNow > probeAlt ? QString("the Sun is at %1 deg (autorun starts below %2)").arg(sunNow, 0, 'f', 1).arg(probeAlt, 0, 'f', 0) : QString()) : tooEarlyToSlew(spec, o.site);
        if (!p.v.contains("ignore-time") && !early.isEmpty()) return idle("too early for tonight: " + early);
    }
    // the dawn planet window counts as observing time: past the last dark block there can still be planets to shoot (23 Dec 2026: the sky cleared at 06:00 over the
    // Jupiter window 06:43-07:26 while autorun said "too late to start tonight")
    const QJsonObject dawnTp = S["twilight_planets"].toObject()["dawn"].toObject();
    const bool dawnPlanetsAhead = !dawnTp["planets"].toArray().isEmpty() && parseZ(dawnTp["end"].toString()) > now.addSecs(15 * 60);
    if (!p.v.contains("ignore-time") && now >= darkEnd.addSecs(-int(num(p, c, "stop-before-dawn")) * 60) && !dawnPlanetsAhead) return idle("too late to start tonight");

    // the forecast alone never writes the night off while the satellite shows the sky clear overhead: plan again with the forecast ignored and let the run's sky monitor
    // decide (22-23 Dec 2026: every model said 97-100% cloud to dawn, the satellite showed it clear from 06:00, and autorun sat on "nothing observable tonight")
    bool forecastOverridden = false;
    if (S["plan"].toArray().isEmpty() && !p.v.contains("min-quality")) {
        const QJsonObject sat = Weather::satelliteCloud(o.site.latDeg, o.site.lonDeg, originDataDir());
        const QDateTime seen = QDateTime::fromString(sat["image_time"].toString(), Qt::ISODate);
        if (sat["ok"].toBool() && sat["cover_5km"].toDouble() < 0.3 && seen.isValid() && seen.secsTo(now) < 90 * 60) {
            Planner::Options o2 = o; o2.minQuality = 0;
            const QJsonObject S2 = Planner::schedule(o2);
            if (S2["ok"].toBool() && !S2["plan"].toArray().isEmpty()) {
                S = S2; o = o2; forecastOverridden = true;
                note({{"autorun", "forecast says nothing observable but the satellite shows it clear overhead; planning with the forecast ignored"},
                      {"satellite_cover_5km", sat["cover_5km"]}, {"image_time", sat["image_time"]}, {"blocks", S2["plan"].toArray().size()}});
            }
        }
    }

    const QString statePath = originDataDir() + "/autorun_state.json";
    QJsonObject all; { QFile f(statePath); if (f.open(QIODevice::ReadOnly)) all = QJsonDocument::fromJson(f.readAll()).object(); }
    QJsonObject st = all[night].toObject();
    auto save = [&] { all[night] = st; QFile f(statePath); if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(QJsonDocument(all).toJson()); };
    const QString runLogPath = originDataDir() + "/run_" + QString(night).remove('-') + ".jsonl";
    if (st["launches"].toInt() > 0) {
        if (pidAlive(qint64(st["pid"].toDouble()))) return idle("run is in progress");
        // a run that failed parks too ("outcome":"failed"), and is relaunched like one that died
        QFile f(runLogPath); const QByteArray rl = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        // all of a night's runs share one log: the last "parked" line says how the last run ended
        QString lastOutcome;
        for (const QByteArray& line : rl.split('\n')) { const QJsonObject j = QJsonDocument::fromJson(line).object(); if (j["decision"].toString() == "parked") lastOutcome = j["outcome"].toString(); }
        // a run that stopped for rain is taken up again once no rain is forecast for the next 90 minutes (unpark, solve and initialise as at dusk): a shower or a
        // forecast blip at 23:00 should not cost a clear spell after midnight (3 Nov 2026: 0.2 mm at 0% chance forecast for 23:00, clear 01:00-03:00)
        const bool afterRain = lastOutcome == "rain";
        if (afterRain) { g_run.o = o; if (rainSoon(90)) return idle("the run stopped for rain; waiting until none is forecast for 90 minutes"); }
        if (!lastOutcome.isEmpty() && lastOutcome != "failed" && !afterRain) return idle("tonight's run has finished");
        const bool failed = lastOutcome == "failed";
        // relaunch unless the same failure has ended the last two runs (it will not fix itself; the e-mail says why) or this is the 6th launch
        QStringList reasons;
        for (const QByteArray& line : rl.split('\n')) { const QJsonObject j = QJsonDocument::fromJson(line).object(); if (j["decision"].toString() == "run_end" && j["outcome"].toString() == "failed") reasons << j["reason"].toString().section(':', 0, 0); }
        if (reasons.size() >= 2 && !reasons.last().isEmpty() && reasons.last() == reasons[reasons.size() - 2]) return idle("the run failed twice for the same reason (" + reasons.last() + "); not relaunching tonight");
        if (st["launches"].toInt() >= 6) return idle("the run was launched 6 times tonight; giving up");
        note({{"autorun", afterRain ? "the rain forecast has cleared; relaunching" : failed ? "run ended in failure; relaunching" : "run process died before parking; relaunching"}});
    }
    if (S["plan"].toArray().isEmpty() && !dawnPlanetsAhead) return idle("nothing observable tonight");
    if (p.v.contains("dry-run")) return {{"ok", true}, {"acted", false}, {"dry_run", true}, {"night", night}, {"forecast_overridden", forecastOverridden}, {"dawn_planets_ahead", dawnPlanetsAhead}, {"would", "start the daemon if needed, connect, initialize if needed, launch run --unattended --mail"}, {"blocks", S["plan"].toArray().size()}};
    g_run = RunState(); g_run.o = o;
    if (rainSoon()) return idle("rain forecast within the hour");

    // daemon: one instance only. The old GUI app would hold the telescope's single client slot.
    if (!call("ping", {}, 3000)["ok"].toBool()) {
        const QString bad = startDaemon(str(p, "telescope", "192.168.1.195"));
        if (!bad.isEmpty()) return idle(bad);
        note({{"autorun", "daemon started"}});
    }
    if (!call("status", {}, 10000)["connected"].toBool()) {
        call("connect", {{"host", str(p, "telescope", "192.168.1.195")}}, 20000);
        sleepMs(3000);
        if (!call("status", {}, 10000)["connected"].toBool()) return idle("telescope does not answer (not put out, or off)");
    }
    if (const QString who = telescopeIdentityProblem(); !who.isEmpty()) return idle(who);       // never move a telescope that is not ours (e.g. the simulator)
    if (!initialised() || st["need_real_init"].toBool()) {
        // satellite cloud overhead (5 km): the night's attempt limits below are lifted while it is clear, so cloudy-evening failures cannot cost a clear spell after midnight
        const QJsonObject sat = Weather::satelliteCloud(o.site.latDeg, o.site.lonDeg, originDataDir());
        const bool satClear = sat["ok"].toBool() && sat["cover_5km"].toDouble() < 0.3, satCloudy = sat["ok"].toBool() && sat["cover_5km"].toDouble() >= 0.7;
        if (st["init_attempts"].toInt() >= (satClear ? 6 : 3)) return idle(QString("mount will not align (%1 attempts); needs a look").arg(st["init_attempts"].toInt()));
        // Before the first init: raise the tube if the tilt sensor says it is low (the GUI's unpark, at most 3 times a night), then take a frame and plate-solve it.
        // The solve proves there are stars to align on and tells us where the tube points; it is advisory for now: after 2 failed solves the initialize is tried anyway.
        {
            const QJsonObject ms = call("mount_status", {}, 15000);
            if (ms.contains("tilt_alt_deg") && ms["tilt_alt_deg"].toDouble() < treeClearDeg()) {
                if (st["unparks"].toInt() >= 3) return idle("tube still low after 3 unpark attempts; needs a look");
                st["unparks"] = st["unparks"].toInt() + 1; save();
                note({{"autorun", "tube is low (tilt sensor); unparking"}, {"tilt", ms["tilt_alt_deg"]}});
                const QJsonObject u = call("unpark", {}, 150000);
                note({{"autorun", "unpark"}, {"result", u}});
                if (!u["ok"].toBool()) return idle("unpark: " + u["error"].toString());
            }
            // Rayleigh-scattered twilight brightens by roughly 1 magnitude per degree of Sun depression, so the first guess is 10^(0.4 (depression - 12)) * 3 s (3 s at -12 deg);
            // `solve` measures the frame first (frame-stats) and, when it is saturated or empty, suggests the exposure that puts the sky about 6000 ADU above black. Up to 5 quick
            // corrections per tick cost seconds each (no solve-field). Every probe is appended to solve_probes.jsonl so the real limit can be read off later.
            const double depr = std::max(0.0, -sunNow);
            double expo = std::clamp(3.0 * std::pow(10.0, 0.4 * (depr - 12.0)), 1e-5, 6.0);
            call("manual", {}, 15000);
            QJsonObject sv;
            for (int attempt = 0; attempt < 5; ++attempt) {
                sv = call("solve", {{"lat_deg", o.site.latDeg}, {"lon_deg", o.site.lonDeg}, {"cpulimit", 40}, {"exposure", expo}, {"iso", 800}, {"binning", 1}}, 200000);
                const QJsonObject fs = sv["stats"].toObject();
                note({{"autorun", "plate solve before init"}, {"attempt", attempt + 1}, {"sun_alt", sunNow}, {"exposure_s", expo}, {"verdict", fs["verdict"]}, {"stars", fs["stars"]}, {"sky_rate", fs["sky_rate_adu_per_s"]}, {"result", sv}});
                { QFile pf(originDataDir() + "/solve_probes.jsonl"); if (pf.open(QIODevice::Append)) pf.write(QJsonDocument(QJsonObject{{"utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"sun_alt", sunNow}, {"exposure_s", expo},
                    {"verdict", fs["verdict"]}, {"median_adu", fs["median_adu"]}, {"stars", fs["stars"]}, {"sky_rate_adu_per_s", fs["sky_rate_adu_per_s"]}, {"solved", sv["solved"].toBool()}, {"summary", sv["summary"]}, {"error", sv["error"]}}).toJson(QJsonDocument::Compact) + "\n"); }
                if (sv["solved"].toBool()) break;
                const QString verdict = sv["verdict"].toString();
                const double next = sv["suggested_exposure_s"].toDouble(0);
                if (sv["skipped"].toBool() && (verdict == "too_bright" || verdict == "too_short") && next > 0 && std::abs(std::log10(next / expo)) > 0.1) { expo = next; continue; }
                break;
            }
            if (sv["solved"].toBool()) { st["solve_fails"] = 0; st["last_solve"] = sv["summary"]; save(); }
            else {
                st["solve_fails"] = st["solve_fails"].toInt() + 1; st["last_solve_error"] = sv["error"]; save();
                // before nautical dark a failed solve just means the sky is still too bright (or cloudy): wait. From -12 deg on, two failures and the initialize is tried anyway.
                if (sunNow > -12.0 || st["solve_fails"].toInt() < 2) return idle(QString("no plate solution yet (%1; Sun %2 deg, %3 s); will retry next tick").arg(sv["error"].toString()).arg(sunNow, 0, 'f', 1).arg(expo, 0, 'g', 3));
                // ...unless the sky is overcast: an initialize needs stars as much as a solve does, and would only use up its 3 attempts on cloud
                const QJsonObject nc = Weather::metarNowcast(o.site.latDeg, o.site.lonDeg, originDataDir(), 15, nullptr);
                // the satellite counts too: the airports can report a broken deck as under 80% while it is solid overhead (a solve that succeeds skips this, so its lag costs nothing)
                if ((nc["ok"].toBool() && nc["cover_pct"].toDouble() >= 80) || satCloudy) {
                    st["solve_fails"] = 1; save();
                    return idle(QString("overcast (%1% cloud now, satellite %2% within 5 km) and no plate solution; not spending an initialize on cloud, will retry next tick")
                                    .arg(nc["cover_pct"].toDouble(), 0, 'f', 0).arg(sat["ok"].toBool() ? QString::number(sat["cover_5km"].toDouble() * 100, 'f', 0) : QString("?")));
                }
                note({{"autorun", "no plate solution twice in the dark; initializing anyway"}});
            }
        }
        st["init_attempts"] = st["init_attempts"].toInt() + 1; save();
        note({{"autorun", "initializing the mount"}});
        QJsonObject r = call("initialize", {{"lat_deg", o.site.latDeg}, {"lon_deg", o.site.lonDeg}, {"timezone", o.timeZone}, {"wait", true}, {"timeout", 300}}, 360000);
        if (!r["ok"].toBool() || r["outcome"].toString().toLower() == "failed") {
            // a failed initialize can leave the tube low, looking into the trees (37 deg, 30 Oct 2026): raise it now so the next try sees sky
            { const QJsonObject u = raiseTubeIfLow(); if (u["raised"].toBool()) note({{"autorun", "tube left low by the failed initialize; raised"}, {"result", u}}); }
            if (starFailure(r) || satCloudy) {
                // no stars (cloud, twilight, or trees in the way): that is weather, not a mount fault, so it does not use up one of the 3 attempts (at most 12 such tries a night,
                // more while the satellite shows it clear overhead). Any failure under satellite cloud counts as weather too (the firmware's -36 "Failed to find focus!" under overcast)
                st["init_attempts"] = st["init_attempts"].toInt() - 1; st["star_fails"] = st["star_fails"].toInt() + 1; save();
                if (st["star_fails"].toInt() > (satClear ? 24 : 12)) return idle("the alignment found too few stars 12 times tonight; waiting for the satellite to show clear sky overhead");
                return idle("initialize: not enough stars for alignment (cloud?); will retry next tick");
            }
            if (str(p, "init-fallback", "off") != "fake-init") return idle("initialize failed: " + r["error"].toString() + r["summary"].toString() + " (will retry; --init-fallback fake-init is off)");
            // Patchy cloud makes the star alignment fail. Fake-initialize (no alignment, just a coordinate frame), point at sky on the other side of the
            // meridian with an ordinary RA/Dec goto, and try the real initialize again on the next tick. The mount is NOT trusted until that succeeds.
            double alt = 0, az = 0; const bool have = readAltAz(&alt, &az);
            const double newAz = have ? std::fmod(360.0 - az + 360.0, 360.0) : 270.0, newAlt = have ? std::clamp(alt, 40.0, 65.0) : 55.0;
            note({{"autorun", "initialize failed; fake-init and move to the other side of the meridian"}, {"why", r["summary"]}, {"to_az", newAz}, {"to_alt", newAlt}});
            const QJsonObject fk = call("initialize", {{"lat_deg", o.site.latDeg}, {"lon_deg", o.site.lonDeg}, {"timezone", o.timeZone}, {"fake", true}, {"wait", true}, {"timeout", 120}}, 180000);
            QJsonObject g = fk["ok"].toBool() ? gotoAltAz(newAlt, newAz, o.site, 240) : fk;
            st["need_real_init"] = true; st["moves"] = st["moves"].toInt() + 1; st["last_init_error"] = r["summary"]; save();
            return idle(QString("initialize failed (%1); fake-init %2, moved to az %3 alt %4 (%5); will retry the real initialize").arg(r["summary"].toString(), fk["ok"].toBool() ? "ok" : "failed").arg(newAz, 0, 'f', 0).arg(newAlt, 0, 'f', 0).arg(g["ok"].toBool() ? "goto ok" : g["error"].toString()));
        }
        // never launch the run on a mount that is not aligned, whatever the initialize call reported
        if (!waitInitialised()) {
            st["need_real_init"] = false; save();
            return idle("initialize returned but the telescope is not initialised (mount not aligned, or TaskController not ready); will retry next tick");
        }
        st["need_real_init"] = false; save();
    }

    if (runActive()) return idle("a run or track session is in progress (run_state.json)");
    // launch the supervisor, detached, logging to its own file
    QProcess run; run.setProgram(QCoreApplication::applicationFilePath());
    run.setArguments({"run", "--unattended", "--iso", str(p, "iso", "800"), "--max-exposure", str(p, "max-exposure", "20"), "--not-before", str(p, "start-after", "dusk"), "--sky-ref", str(p, "sky-ref", "0"), "--glow-ref", str(p, "glow-ref", "60"), "--port", QString::number(g_port)});
    if (!p.v.contains("no-mail")) run.setArguments(run.arguments() << "--mail");
    if (p.v.contains("stop-for-rain")) run.setArguments(run.arguments() << "--stop-for-rain");
    if (forecastOverridden) run.setArguments(run.arguments() << "--min-quality" << "0");     // the run plans for itself: it must ignore the forecast too
    run.setStandardOutputFile(originDataDir() + "/autorun_" + QString(night).remove('-') + ".log", QIODevice::Append);
    run.setStandardErrorFile(originDataDir() + "/autorun_" + QString(night).remove('-') + ".log", QIODevice::Append);
    qint64 pid = 0;
    if (!run.startDetached(&pid)) return failure("could not launch run");
    st["launches"] = st["launches"].toInt() + 1; st["pid"] = double(pid); st["launched"] = now.toString(Qt::ISODate); save();
    const QJsonObject fc = g_wx;
    if (!p.v.contains("no-mail")) Mail::send(QString("[Origin] unattended run started (%1)").arg(night),
               QString("The telescope answered and the mount is aligned, so the unattended run has started for night %1 (launch %2, pid %3).\n\nBlocks planned: %4. Dark until %5 local.\nIt will e-mail a summary when it ends. To stop it: touch %6 and kill %3, or run: OriginHeadless park.\nLog: %7\n")
                   .arg(night).arg(st["launches"].toInt()).arg(pid).arg(S["plan"].toArray().size()).arg(darkEnd.toTimeZone(QTimeZone(o.timeZone.toUtf8())).toString("HH:mm"), off, originDataDir() + "/autorun_" + QString(night).remove('-') + ".log"));
    return {{"ok", true}, {"acted", true}, {"night", night}, {"launched_pid", double(pid)}, {"launches", st["launches"]}};
}

// ---------------------------------------------------------------- server

#ifdef Q_OS_UNIX
int g_sigPipe[2] = {-1, -1};
void onSignal(int) { const char b = 1; if (g_sigPipe[1] >= 0) { ssize_t r = write(g_sigPipe[1], &b, 1); (void)r; } }

void daemonize()
{
    if (fork() > 0) _exit(0);
    setsid();
    if (fork() > 0) _exit(0);
    umask(027);
    const int nul = open("/dev/null", O_RDWR);
    dup2(nul, 0); dup2(nul, 1); if (nul > 2) close(nul);       // stderr stays: it becomes the log when --log-file is not given and the caller redirected it
}
#endif

QFile* g_log = nullptr;
void logHandler(QtMsgType, const QMessageLogContext&, const QString& msg)
{
    const QByteArray line = QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toUtf8() + " " + msg.toUtf8() + "\n";
    if (g_log) { g_log->write(line); g_log->flush(); } else { std::fwrite(line.constData(), 1, size_t(line.size()), stderr); std::fflush(stderr); }
}

int serve(const Parsed& p, int& argc, char** argv)
{
    const QString pidfile = str(p, "pidfile");
    if (!pidfile.isEmpty()) {                                    // refuse a second instance: the telescope accepts one client and the port has one owner
        QFile f(pidfile);
        if (f.open(QIODevice::ReadOnly)) {
            const qint64 old = f.readAll().trimmed().toLongLong();
#ifdef Q_OS_UNIX
            if (old > 0 && kill(pid_t(old), 0) == 0) { std::puts(QJsonDocument(failure(QString("already running (pid %1, %2)").arg(old).arg(pidfile))).toJson(QJsonDocument::Compact).constData()); return 1; }
#endif
        }
    }
#ifdef Q_OS_UNIX
    if (p.v.contains("daemon")) daemonize();                     // before QCoreApplication exists: no threads to lose across the fork
#endif
    QCoreApplication app(argc, argv);
    QFile logFile;
    if (p.v.contains("log-file")) { logFile.setFileName(str(p, "log-file")); if (logFile.open(QIODevice::WriteOnly | QIODevice::Append)) g_log = &logFile; }
    qInstallMessageHandler(logHandler);
    const quint16 port = quint16(p.v.contains("control-port") ? str(p, "control-port").toInt() : qEnvironmentVariableIsSet("ORIGIN_CONTROL_PORT") ? qEnvironmentVariable("ORIGIN_CONTROL_PORT").toInt() : 8765);
    OriginBackend backend;
    ControlServer server(&backend, p.v.contains("control-raw"));
    server.setCacheEnabled(!p.v.contains("no-cache"));
    if (!server.listen(port)) { qCritical() << "cannot listen on 127.0.0.1:" << port; std::puts(QJsonDocument(failure(QString("cannot listen on 127.0.0.1:%1 (is another instance running?)").arg(port))).toJson(QJsonDocument::Compact).constData()); return 1; }
    if (!pidfile.isEmpty()) { QFile f(pidfile); if (f.open(QIODevice::WriteOnly)) f.write(QByteArray::number(qint64(QCoreApplication::applicationPid())) + "\n"); }
#ifdef Q_OS_UNIX
    if (pipe(g_sigPipe) == 0) {
        QSocketNotifier notifier(g_sigPipe[0], QSocketNotifier::Read);
        QObject::connect(&notifier, &QSocketNotifier::activated, &app, [&]() { char b; ssize_t r = read(g_sigPipe[0], &b, 1); (void)r; qInfo() << "signal received: saving the stack and shutting down"; server.shutdown(); });
        struct sigaction sa; sa.sa_handler = onSignal; sigemptyset(&sa.sa_mask); sa.sa_flags = SA_RESTART;
        sigaction(SIGTERM, &sa, nullptr); sigaction(SIGINT, &sa, nullptr); sigaction(SIGHUP, &sa, nullptr);
        signal(SIGPIPE, SIG_IGN);
#endif
        qInfo() << "OriginHeadless control server on 127.0.0.1:" << port << (p.v.contains("control-raw") ? "(raw commands enabled)" : "");
        const QString host = str(p, "connect");
        if (!host.isEmpty()) QTimer::singleShot(0, &app, [&]() { const bool up = backend.connectToTelescope(host, p.v.contains("telescope-port") ? str(p, "telescope-port").toInt() : 80); qInfo() << "connect" << host << up; if (up) server.declareConfiguredFilter(); });
        const int rc = app.exec();
        if (!pidfile.isEmpty()) QFile::remove(pidfile);
        qInfo() << "stopped";
        return rc;
#ifdef Q_OS_UNIX
    }
    return 1;
#endif
}

void print(const QJsonObject& o, bool pretty)
{
    const QByteArray b = QJsonDocument(o).toJson(pretty ? QJsonDocument::Indented : QJsonDocument::Compact);
    std::fwrite(b.constData(), 1, size_t(b.size()), stdout); if (!pretty) std::fputc('\n', stdout); std::fflush(stdout);
}

}   // namespace

int main(int argc, char* argv[])
{
    QStringList args; for (int i = 1; i < argc; ++i) args << QString::fromLocal8Bit(argv[i]);
    g_port = qEnvironmentVariableIsSet("ORIGIN_CONTROL_PORT") ? qEnvironmentVariable("ORIGIN_CONTROL_PORT").toInt() : 8765;
    bool pretty = false;
    for (int i = 0; i < args.size();) {                    // global options may appear anywhere
        if (args[i] == "--pretty") { pretty = true; args.removeAt(i); }
        else if (args[i] == "--fresh") { g_fresh = true; args.removeAt(i); }
        else if (args[i] == "--port" && i + 1 < args.size()) { g_port = args[i + 1].toInt(); args.remove(i, 2); }
        else ++i;
    }
    if (args.removeAll("--headless")) { if (args.isEmpty() || args[0].startsWith("--")) args.prepend("serve"); }     // compatibility with CelestronOriginMonitor --headless
    if (args.isEmpty() || args[0] == "help" || args[0] == "--help" || args[0] == "-h") { print(catalogue(), true); return args.isEmpty() ? 2 : 0; }
    if (args[0] == "serve" && args.contains("--control-port")) { /* parsed below */ }

    const Cmd* cmd = nullptr; for (const Cmd& c : commands()) if (c.name == args[0]) cmd = &c;
    if (!cmd) { print({{"ok", false}, {"error", "unknown command: " + args[0]}, {"hint", "run: OriginHeadless commands"}}, pretty); return 2; }
    const QStringList rest = args.mid(1);
    if (rest.contains("--help")) { QJsonObject one; for (const QJsonValue& v : catalogue()["commands"].toArray()) if (v.toObject()["name"] == cmd->name) one = v.toObject(); one["ok"] = true; print(one, true); return 0; }
    const Parsed p = parseArgs(*cmd, rest);
    if (!p.error.isEmpty()) { print({{"ok", false}, {"error", p.error}, {"hint", "run: OriginHeadless " + cmd->name + " --help"}}, pretty); return 2; }

    if (cmd->name == "serve") return serve(p, argc, argv);
    QCoreApplication app(argc, argv);
    QJsonObject out;
    if (cmd->name == "commands") out = catalogue();
    else if (cmd->name == "schedule") out = cmdSchedule(p, *cmd);
    else if (cmd->name == "fieldrot") { Astro::Site s{num(p, *cmd, "lat"), num(p, *cmd, "lon")}; out = Planner::fieldRotation(num(p, *cmd, "ra-hours"), num(p, *cmd, "dec-deg"), s, num(p, *cmd, "tol"), num(p, *cmd, "hours")); }
    else if (cmd->name == "moon") out = cmdMoon(p, *cmd);
    else if (cmd->name == "briefing") out = cmdBriefing(p, *cmd);
    else if (cmd->name == "mail-login") out = Mail::login();
    else if (cmd->name == "mail-test") out = cmdMailTest(p, *cmd);
    else if (cmd->name == "backup") out = cmdBackup(p, *cmd);
    else if (cmd->name == "run") out = cmdRun(p, *cmd);
    else if (cmd->name == "autorun") out = cmdAutorun(p, *cmd);
    else if (cmd->name == "survey") out = cmdSurvey(p, *cmd);
    else if (cmd->name == "sky-survey") out = cmdSkySurvey(p, *cmd);
    else if (cmd->name == "flats") out = cmdFlats(p, *cmd);
    else if (cmd->name == "flat-analyze") out = cmdFlatAnalyze(p, *cmd);
    else if (cmd->name == "forecast-accuracy") out = forecastAccuracy();
    else if (cmd->name == "radar-rain") out = Weather::radarRain(num(p, *cmd, "lat"), num(p, *cmd, "lon"), int(num(p, *cmd, "ahead")), num(p, *cmd, "heavy"));
    else if (cmd->name == "allsky-stars") {
        const QString file = str(p, "file", ""); QFile f(file);
        QDateTime t = QDateTime::fromString(str(p, "time", ""), Qt::ISODate);
        if (!t.isValid()) { t = QDateTime::fromString(QFileInfo(file).fileName().left(13), "yyyyMMdd_HHmm"); t.setTimeZone(QTimeZone::UTC); t = t.addSecs(30); }
        if (!f.open(QIODevice::ReadOnly)) out = QJsonObject{{"ok", false}, {"error", "cannot read " + file}};
        else if (!t.isValid()) out = QJsonObject{{"ok", false}, {"error", "no --time and the file name is not yyyyMMdd_HHmm"}};
        else { out = Weather::allSkyStars(f.readAll(), t.toUTC(), originDataDir(), false); out["time"] = t.toUTC().toString(Qt::ISODate); }
    }
    else if (cmd->name == "sky-report") {
        const double cv = std::max(0.0, std::min(100.0, num(p, *cmd, "cover")));
        QFile f(originDataDir() + "/sky_report.json");
        if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(QJsonObject{{"cover_pct", cv}, {"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}}).toJson());
        // keep the all-sky frame with its label: the camera's cover estimate is calibrated against these (allsky_labelled/, labels.jsonl)
        const QString dir = originDataDir() + "/allsky_labelled"; QDir().mkpath(dir);
        const QString stamp = QDateTime::currentDateTimeUtc().toString("yyyyMMdd_HHmmss"), img = originDataDir() + "/allsky_latest.jpg";
        if (QFile::exists(img)) QFile::copy(img, dir + "/" + stamp + "_" + QString::number(int(cv)) + ".jpg");
        QFile lf(dir + "/labels.jsonl");
        if (lf.open(QIODevice::Append)) lf.write(QJsonDocument(QJsonObject{{"time", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)}, {"cover_pct", cv}, {"file", stamp + "_" + QString::number(int(cv)) + ".jpg"}}).toJson(QJsonDocument::Compact) + "\n");
        out = QJsonObject{{"ok", true}, {"cover_pct", cv}, {"note", "used for 90 minutes (the observer outweighs the camera and the airports); forecast hours near now follow the models that agree with it; the all-sky frame is kept as a labelled example"}};
    }
    else if (cmd->name == "goto-altaz") out = cmdGotoAltAz(p, *cmd);
    else if (cmd->name == "body") out = cmdBody(p, *cmd);
    else if (cmd->name == "goto-body") out = cmdGotoBody(p, *cmd);
    else if (cmd->name == "planets") out = cmdPlanets(p, *cmd);
    else if (cmd->name == "track") out = cmdTrack(p, *cmd);
    else if (cmd->name == "mosaic") out = cmdMosaic(p, *cmd);
    else if (cmd->name == "extras") out = cmdExtras(p, *cmd);
    else if (cmd->name == "now") out = cmdNow(p, *cmd);
    else if (cmd->name == "weather") out = cmdWeather(p, *cmd);
    else if (cmd->name == "go") out = cmdGo(p, *cmd);
    else if (cmd->name == "park") out = cmdPark();
    else if (cmd->name == "focus-sweep") out = cmdFocusSweep(p, *cmd);
    else if (cmd->name == "hostalign") out = cmdHostAlign(p, *cmd);
    else {
        QJsonObject req{{"cmd", cmd->server}};
        for (const Arg& a : cmd->args) {
            if (p.v.contains(a.name)) req[keyOf(a)] = typed(a, p.v[a.name]);
            else if (!a.def.isEmpty() && a.type != 'n' && a.type != 'b' && (cmd->name == "initialize" || cmd->name == "send" || cmd->name == "snapshot" || cmd->name == "goto" || cmd->name == "focuser-move" || cmd->name == "events" || cmd->name == "focus" || cmd->name == "analysis"))
                req[keyOf(a)] = typed(a, a.def);
        }
        if (cmd->name == "sequence" && !req.contains("action")) req["action"] = "status";
        if (cmd->name == "target" && !req.contains("reset")) req.remove("reset");
        const int timeout = std::max(120, req["timeout"].toInt() + 60) * 1000;
        out = call(req, timeout);
        if (cmd->name == "initialize" && out.contains("summary")) std::fprintf(stderr, "%s: %s\n", qPrintable(out["outcome"].toString().toUpper()), qPrintable(out["summary"].toString()));
    }
    const bool text = cmd->name == "schedule" && p.v.contains("text") && out["ok"].toBool();
    if (text) { std::fputs(qPrintable(out["text"].toString()), stdout); return 0; }
    print(out, pretty);
    return out["ok"].toBool() ? 0 : 1;
}
