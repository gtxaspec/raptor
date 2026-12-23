/*
 * raptorctl_help.c -- Help text table and usage display
 */

#include <stdio.h>
#include <string.h>

#include "raptorctl.h"

const struct help_entry help_entries[] = {
	{NULL, "status                              Show daemon status"},
	{NULL, "memory                              Show memory usage (private/shared)"},
	{NULL, "cpu                                 Show CPU usage (1s sample)"},
	{NULL, "config get <section> <key>           Read config value"},
	{NULL, "config get <section>                Show all keys in section"},
	{NULL, "config set <section> <key> <value>  Set config value"},
	{NULL, "config save                         Save running config to disk"},
	{NULL, "<daemon> status                     Show daemon details"},
	{NULL, "<daemon> config                     Show running config"},
	{NULL, "<daemon> start                      Start daemon"},
	{NULL, "<daemon> stop                       Stop daemon (clean shutdown)"},
	{NULL, "<daemon> restart                    Restart daemon (clean re-exec)"},
	{NULL,
	 "<daemon> set-log-level <level>      Set log level (fatal|error|warn|info|debug|trace)"},
	{NULL, "<daemon> get-log-level              Show current log level"},
	{NULL, "<daemon> <cmd> [args...]            Send command"},
	{"rvd", "set-rc-mode <ch> <mode> [bps]       Change rate control mode"},
	{"rvd", "set-bitrate <ch> <bps>              Change bitrate"},
	{"rvd", "set-gop <ch> <length>               Change GOP length"},
	{"rvd", "set-fps <ch> <fps>                  Change frame rate"},
	{"rvd", "set-sensor-fps <fps>                Sensor rate override, 0=base (transient)"},
	{"rvd", "get-sensor-fps                      Show sensor rate and boot base"},
	{"rvd", "set-qp-bounds <ch> <min> <max>      Change QP range"},
	{"rvd", "set-qp-bounds-per-frame <ch> ...    Per-frame QP (iMin iMax pMin pMax)"},
	{"rvd", "set-max-pic-size <ch> <iK> <pK>     Max I/P frame size (kbits)"},
	{"rvd", "set-h264-trans <ch> <offset>        H.264 chroma QP offset [-12..12]"},
	{"rvd", "set-h265-trans <ch> <cr> <cb>       H.265 chroma QP offsets [-12..12]"},
	{"rvd", "set-roi <ch> <idx> ...              ROI region (en x y w h qp)"},
	{"rvd", "set-super-frame <ch> <mode> ...     Super frame (mode iThr pThr)"},
	{"rvd", "set-pskip <ch> <en> <maxf>          P-skip (enable max_frames)"},
	{"rvd", "set-srd <ch> <en> <level>           Static refresh (enable level)"},
	{"rvd", "set-enc-denoise <ch> ...             Encoder denoise (en type iQP pQP)"},
	{"rvd", "set-gdr <ch> <en> <cycle>           GDR (enable cycle)"},
	{"rvd", "set-enc-crop <ch> <en> <x y w h>    Encoder crop"},
	{"rvd", "enc-set <ch> <param> <value>        Set encoder parameter"},
	{"rvd", "enc-get <ch> <param>                Get encoder parameter"},
	{"rvd", "enc-list [ch]                       List encoder parameters"},
	{"rvd", "get-enc-caps                        Show encoder capabilities"},
	{"rvd", "get-h264-trans <ch>                 Show H.264 chroma QP offset"},
	{"rvd", "get-h265-trans <ch>                 Show H.265 chroma QP offsets"},
	{"rvd", "get-roi <ch> <idx>                  Show ROI region"},
	{"rvd", "get-super-frame <ch>                Show super frame config"},
	{"rvd", "get-pskip <ch>                      Show P-skip config"},
	{"rvd", "get-srd <ch>                        Show SRD config"},
	{"rvd", "get-enc-denoise <ch>                Show encoder denoise config"},
	{"rvd", "get-gdr <ch>                        Show GDR config"},
	{"rvd", "get-enc-crop <ch>                   Show encoder crop"},
	{"rvd", "get-bitrate <ch>                    Show target + avg bitrate"},
	{"rvd", "get-fps <ch>                        Show frame rate"},
	{"rvd", "get-gop <ch>                        Show GOP length"},
	{"rvd", "get-qp-bounds <ch>                  Show QP range"},
	{"rvd", "get-rc-mode <ch>                    Show rate control mode"},
	{"rvd", "request-idr [channel]               Request keyframe"},
	{"rvd", "stream-stop <ch>                    Stop stream pipeline"},
	{"rvd", "stream-start <ch>                   Start stopped stream"},
	{"rvd", "stream-restart <ch>                 Restart stream pipeline"},
	{"rvd", "set-codec <ch> <h264|h265>          Change codec (requires restart)"},
	{"rvd", "set-resolution <ch> <w> <h>         Change resolution (requires restart)"},
	{"rvd", "set-jpeg-quality <jpeg_ch> <1-100>    Change JPEG quality (restarts channel)"},
	{"rvd", "save <format> <file> [ch]            Save a snapshot (jpeg | raw = NV12 | bayer = "
		"sensor RAW)"
		"from video ch)"},
	{"rvd", "request-pskip <ch>                  Request P-skip"},
	{"rvd", "request-gdr <ch> <frames>           Request GDR"},
	{"rvd", "set-brightness <val>                ISP brightness (camera units, or auto)"},
	{"rvd", "set-contrast <val>                  ISP contrast (camera units, or auto)"},
	{"rvd", "set-saturation <val>                ISP saturation (camera units, or auto)"},
	{"rvd", "set-sharpness <val>                 ISP sharpness (camera units, or auto)"},
	{"rvd", "set-hue <val>                       ISP hue (camera units, or auto)"},
	{"rvd", "set-sinter <val>                    Spatial NR (camera units, or auto)"},
	{"rvd", "set-temper <val>                    Temporal NR (camera units, or auto)"},
	{"rvd", "set-hflip <0|1>                     Horizontal flip"},
	{"rvd", "set-vflip <0|1>                     Vertical flip"},
	{"rvd", "set-antiflicker <0|1|2>             Off/50Hz/60Hz"},
	{"rvd", "set-ae-comp <val>                   AE compensation (camera units, or auto)"},
	{"rvd", "set-max-again <val>                 Max analog gain"},
	{"rvd", "set-max-dgain <val>                 Max digital gain"},
	{"rvd",
	 "set-dpc <val>                       Dead pixel correction (camera units, or auto)"},
	{"rvd",
	 "set-drc <val>                       Dynamic range compression (camera units, or auto)"},
	{"rvd",
	 "set-highlight-depress <val>         Highlight suppression (camera units, or auto)"},
	{"rvd",
	 "set-backlight-comp <val>            Backlight compensation (camera units, or auto)"},
	{"rvd", "set-defog <0|1>                     Defog enable"},
	{"rvd", "set-defog-strength <val>            Defog strength (camera units, or auto)"},
	{"rvd", "set-wdr <0|1>                       Wide dynamic range enable"},
	{"rvd", "set-wb <mode> [r] [b] [g]           White balance (g: T41 manual only)"},
	{"rvd", "get-wb                              Show white balance settings"},
	{"rvd", "get-rgb-coefft                      Show AWB RGB channel offsets"},
	{"rvd",
	 "set-rgb-coefft <r> <g> <b>          Set AWB RGB channel offsets (~1024 = neutral)"},
	{"rvd", "get-isp                             Show all ISP settings"},
	{"rvd", "get-exposure                        Show exposure info"},
	{"rvd", "set-running-mode <day|night>        Set ISP mode only (no GPIO)"},
	{"rsd", "clients                             List connected clients"},
	{"rsd", "set-backchannel-codecs <list>       Offered talk-back codecs, e.g. pcmu,opus"
		" (\"\" = all)"},
	{"rad", "set-codec <codec>                   Change audio codec (restart)"},
	{"rad", "set-sample-rate <Hz>                Input sample rate (restarts pipeline)"},
	{"rad", "set-volume <val>                    Input volume"},
	{"rad", "set-gain <val>                      Input gain"},
	{"rad", "set-alc-gain <0-7>                  ALC gain (T21/T31 only)"},
	{"rad", "mute                                Mute audio input"},
	{"rad", "unmute                              Unmute audio input"},
	{"rad", "ai-disable                          Disable audio input pipeline"},
	{"rad", "ai-enable                           Enable audio input pipeline"},
	{"rad", "set-aec <0|1>                        Acoustic echo cancellation"},
	{"rad", "set-ns <0|1> [0-3]                  Noise suppression level"},
	{"rad", "set-hpf <0|1>                       High-pass filter"},
	{"rad", "set-agc <0|1> [target] [comp]       Automatic gain control"},
	{"rad", "ao-set-volume <val>                 Speaker volume"},
	{"rad", "ao-set-gain <val>                   Speaker gain"},
	{"rad", "ao-set-sample-rate <Hz>             Speaker sample rate"},
	{"rad", "ao-drain                            Wait until queued speaker audio has played"},
	{"rad", "ao-mute                             Mute speaker (soft fade)"},
	{"rad", "ao-unmute                           Unmute speaker (soft fade)"},
	{"rad", "ao-disable                          Disable audio output pipeline"},
	{"rad", "ao-enable                           Enable audio output pipeline"},
	{"rod", "enable                               Enable OSD rendering"},
	{"rod", "disable                              Disable OSD (clear all regions)"},
	{"rod", "set-time-format <fmt>               Set time format (strftime)"},
	{"rod", "privacy [on|off] [channel]          Toggle privacy mode"},
	{"rod", "elements                            List all OSD elements"},
	{"rod", "add-element <name> [key=val]...     Create OSD element"},
	{"rod", "remove-element <name>               Remove OSD element"},
	{"rod", "set-element <name> [key=val]...     Modify element property"},
	{"rod", "show-element <name>                 Show element"},
	{"rod", "hide-element <name>                 Hide element"},
	{"rod", "set-var <name> <value>              Set template variable"},
	{"rod", "receipt [name] <text>               Append receipt line"},
	{"rod", "receipt-clear [name]                Clear receipt display"},
	{"rod", "set-position <elem> <pos>           Move element (named or x,y)"},
	{"rod", "set-font-size <10-72>               Global font size"},
	{"rod", "set-font-color <0xAARRGGBB>         Global text color"},
	{"rod", "set-stroke-color <0xAARRGGBB>       Global stroke color"},
	{"rod", "set-stroke-size <0-5>               Global stroke width"},
	{"ric", "mode <auto|day|night>               Set day/night mode (GPIO + ISP)"},
	{"ric", "isp-mode <day|night>                Set ISP mode only (no GPIO)"},
	{"ric", "ircut <day|night>                   Drive the IR-cut filter alone (until next "
		"auto switch)"},
	{"ric", "ir850 <on|off>                      Drive the 850nm LED bank alone (ignores "
		"enable flag)"},
	{"ric", "ir940 <on|off>                      Drive the 940nm LED bank alone (ignores "
		"enable flag)"},
	{"ric", "set-threshold <key> <val>           Set day/night threshold"},
	{"ric", "set-trigger <luma|gain|adc|photo>   Switch the trigger live (state re-armed)"},
	{"ric", "get-thresholds                      Show all thresholds"},
	{"rhd", "clients                             List connected clients"},
	{"rwd", "clients                             List connected clients"},
	{"rwd", "share                               Show WebTorrent share URL"},
	{"rwd", "share-rotate                        Generate new share key"},
	{"rmr", "enable                               Enable recording"},
	{"rmr", "disable                              Disable recording (closes segments)"},
	{"rmr", "start                               Start motion clip"},
	{"rmr", "stop                                Stop motion clip"},
	{"rmr",
	 "sign-status                         Show provenance signing state + key fingerprint"},
	{"rmr",
	 "export-pubkey                       Print the Ed25519 public key (hex) for rverify"},
	{"rmr", "pause                               Pause continuous recording (clips go on)"},
	{"rmr", "resume                              Resume continuous recording"},
	{"rmr", "lock [after-sec]                    Protect the current and previous segments"},
	{"rmr", "catalog-status                      Unindexed recordings and the index job"},
	{"rmr", "catalog-index                       Index recordings that have no line"},
	{"rmr", "catalog-rebuild                     Check the catalog against the files, fix it"},
	{"rmr", "timelapse-status                    Show timelapse state and current file"},
	{"rmr", "timelapse-enable                    Enable timelapse capture"},
	{"rmr", "timelapse-disable                   Disable timelapse (closes the file)"},
	{"rmr", "timelapse-set <key> <value>         Set interval or playback_fps live"},
	{"rmr", "timelapse-snap                      Capture one sample now"},
	{"rai", "ivs-detections                       Detections of the last run (as rvd's)"},
	{"rmd", "sensitivity <0-4>                   Set motion sensitivity"},
	{"rmd", "skip-frames <N>                      Set IVS skip frame count"},
	{"rtd", "status                              Show GPS fix and acceleration"},
	{"rcd", "status                              External cameras: state, firmware, streams"},
	{"rcd", "reconnect [n]                       Reconnect camera n (all without n)"},
	{"rtd", "set-speed-unit <kmh|mph>            OSD speed unit (live)"},
	{"rtd", "set-impact-g <g>                    Impact threshold (live; park mode)"},
	{"rtd", "event                               Manual event: protect the moment"},
	{NULL, "test-motion [sec]                   Trigger clip recording (default 10s)"},
	{"rsp", "start                               Start push stream"},
	{"rsp", "stop                                Stop push stream"},
	{"rsp", "set-url <url>                       Change target URL (reconnects; rtmp://, "
		"rtmps://, udp://)"},
	{"rsr", "clients                             List connected SRT clients"},
	{NULL, "<daemon> set-affinity <cpu>          Pin daemon to CPU core"},
	{NULL, "<daemon> get-affinity                Show CPU affinity and sched policy"},
	{NULL, NULL}};

static int same_section(const char *a, const char *b)
{
	if (a == b)
		return 1;
	if (!a || !b)
		return 0;
	return strcmp(a, b) == 0;
}

void daemon_help(const char *name)
{
	printf("\nCommands:\n"
	       "  status                              Show status\n"
	       "  config                              Show running config\n");
	for (const struct help_entry *e = help_entries; e->text; e++) {
		if (e->daemon && strcmp(e->daemon, name) == 0)
			printf("  %s\n", e->text);
	}
}

void usage(FILE *out)
{
	fprintf(out, "Usage: raptorctl <command>\n\nCommands:\n");
	const char *cur = NULL;
	for (const struct help_entry *e = help_entries; e->text; e++) {
		if (!same_section(e->daemon, cur)) {
			if (e->daemon)
				fprintf(out, "\n%s commands:\n", e->daemon);
			else if (cur)
				fprintf(out, "\n");
			cur = e->daemon;
		}
		if (e->daemon)
			fprintf(out, "  %s %s\n", e->daemon, e->text);
		else
			fprintf(out, "  %s\n", e->text);
	}
	fprintf(out,
		"\nJSON mode:\n"
		"  -j '{\"daemon\":\"rvd\",\"cmd\":\"...\"}'\n"
		"  -j "
		"'[{\"daemon\":\"rvd\",\"cmd\":\"...\"},{\"daemon\":\"rad\",\"cmd\":\"...\"}]'\n");
	fprintf(out, "\nDaemons: rvd, rsd, rad, rod, rhd, ric, rmr, rmd, rwd, rwc, rfs, rsp, rsr, "
		     "rai\n");
}
