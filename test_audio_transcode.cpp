/* Regression test for issue #760: G.711 audio must reach MP4 recordings.
 *
 * Drives the real media_writer with synthesized H.264 (hand-built SPS/PPS,
 * one I_PCM IDR frame, P_Skip frames) and G.711 packets, then reads the MP4
 * back with ffprobe/ffmpeg from PATH (the staged libav has no mp4 demuxer).
 *
 * Needs the development headers bc-server.h pulls in (libconfig, pugixml,
 * libbsd, opencv). Build and run from a configured tree (STAGE defaults to
 * $(TOPDIR)/stage):
 *
 *   g++ -std=c++14 -o /tmp/test_audio_transcode test_audio_transcode.cpp \
 *       server/media_writer.cpp lib/input_device.cpp -Ilib -Iserver \
 *       -isystem $(STAGE)/include -L$(STAGE)/lib -Wl,-rpath,$(STAGE)/lib \
 *       -lavformat -lavcodec -lswresample -lswscale -lavutil -lpthread \
 *       && /tmp/test_audio_transcode
 *
 * Expected output: AUDIO-TRANSCODE-ALL-PASS
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include <string.h>
#include <unistd.h>
#include <string>
#include <vector>
#include <memory>
#include "bc-server.h"
#include "media_writer.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Log lines the tests assert on; reset before every scenario */
static int audio_err_logs = 0, gap_warn_logs = 0;

extern "C" void bc_log(enum log_level l, const char *msg, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, msg);
	vsnprintf(buf, sizeof(buf), msg, ap);
	va_end(ap);
	if (l == Warning && strstr(buf, "Audio transcode failed")) audio_err_logs++;
	if (l == Warning && strstr(buf, "Audio timestamp gap")) gap_warn_logs++;
}

static int failures = 0;
#define CHECK(cond, name) do { bool ok_ = (cond); \
	printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); failures += !ok_; } while (0)

/* Exposes the transcode state of the writer under test */
struct test_writer : media_writer { bool transcoding() const { return audio_transcode_active; } };

static const char SPS_PPS[] = { 0,0,0,1, 0x67,0x42,0x00,0x0a,(char)0xda,0x79, 0,0,0,1, 0x68,(char)0xce,0x38,(char)0x80 };
static const unsigned char IDR_HEAD[] = { 0,0,0,1, 0x65,0x88,0x84,0x86,0x80 };
/* Silent AAC-LC raw frame and the AudioSpecificConfig for 8 kHz mono */
static const unsigned char AAC_FRAME[] = { 0,0,0,7 };
static const char AAC_ASC[] = { 0x15, (char)0x88 };

static uint8_t lin2ulaw(int s)
{
	int sign = (s >> 8) & 0x80, exp = 7;
	if (sign) s = -s;
	if (s > 32635) s = 32635;
	s += 0x84;
	for (int m = 0x4000; !(s & m) && exp > 0; m >>= 1) exp--;
	return ~(sign | (exp << 4) | ((s >> (exp + 3)) & 0xf));
}

static uint8_t lin2alaw(int s)
{
	int mask = 0xd5, seg = 0;
	s >>= 3;
	if (s < 0) { mask = 0x55; s = -s - 1; }
	while (seg < 8 && s > (0x20 << seg) - 1) seg++;
	if (seg >= 8) return 0x7f ^ mask;
	return ((seg << 4) | ((s >> (seg < 2 ? 1 : seg)) & 0xf)) ^ mask;
}

struct scenario {
	const char *name;
	enum AVCodecID codec;
	int rate, channels;
	double audio_start, duration;
	int pkt_samples;
	int garbage;		/* every Nth packet is preceded by an empty and a 1-byte packet */
	int audio_packets;	/* -1: fill the duration */
	bool transcode;		/* G.711 goes through the AAC transcoder */
	bool rms;		/* decoded audio is not silent */
	double min_dur, max_dur;
	int out_rate;		/* expected AAC rate, 0: same as rate */
	double gap_start, gap_end;	/* audio packets dropped in [gap_start, gap_end) */
};

static std::string tmp_dir;
static std::vector<std::string> made;

static std::string out_path(const std::string &name)
{
	made.push_back(tmp_dir + "/" + name + ".mp4");
	return made.back();
}

static std::string sh(const std::string &cmd)
{
	std::string out;
	char buf[4096];
	FILE *f = popen(cmd.c_str(), "r");
	for (size_t n; f && (n = fread(buf, 1, sizeof(buf), f)) > 0;) out.append(buf, n);
	if (f) pclose(f);
	return out;
}

/* System tools: the staged libav has no mp4 demuxer */
static std::string probe(const std::string &f, const char *what)
{
	return sh(std::string("env -u LD_LIBRARY_PATH ffprobe -v error ") + what + " " + f + " 2>&1");
}

static bool decodes_clean(const std::string &f)
{
	return sh("env -u LD_LIBRARY_PATH ffmpeg -v error -i " + f + " -f null - 2>&1; echo rc=$?") == "rc=0\n";
}

static double audio_rms(const std::string &f)
{
	std::string pcm = sh("env -u LD_LIBRARY_PATH ffmpeg -v error -i " + f + " -map 0:a:0 -f s16le -ac 1 -ar 8000 - 2>/dev/null");
	size_t n = pcm.size() / 2;
	double sum = 0;
	for (size_t i = 0; i < n; i++)
		sum += pow((int16_t)((uint8_t)pcm[2 * i] | ((uint8_t)pcm[2 * i + 1] << 8)), 2);
	return n ? sqrt(sum / n) : 0;
}

static bool has(const std::string &s, const std::string &what) { return s.find(what) != std::string::npos; }

/* Both streams must have packets and dts must strictly increase per stream
 * (video 0, audio 1); any unparsable line (error text, N/A) fails. */
static bool dts_monotonic(const std::string &f)
{
	std::string out = probe(f, "-show_entries packet=stream_index,dts_time -of csv=p=0");
	double last[2] = { -1e9, -1e9 }, dts;
	int count[2] = { 0, 0 };
	const char *p = out.c_str();
	int idx, n;
	while (sscanf(p, "%d,%lf%n", &idx, &dts, &n) == 2) {
		if (idx < 0 || idx > 1 || dts <= last[idx]) return false;
		last[idx] = dts;
		count[idx]++;
		for (p += n; *p == '\n' || *p == '\r'; p++) ;
	}
	return count[0] > 0 && count[1] > 0 && *p == '\0';
}

static stream_packet make_packet(const std::shared_ptr<stream_properties> &sp, const uint8_t *src,
				 unsigned size, int type, int64_t us, bool key)
{
	uint8_t *d = new uint8_t[size ? size : 1];
	if (size) memcpy(d, src, size);
	stream_packet p(d, sp);
	p.size = size;
	p.type = type;
	p.pts = p.dts = us;
	p.flags = key ? stream_packet::KeyframeFlag : 0;
	return p;
}

/* Records one MP4 segment; returns false if open or any write_packet failed */
static bool record(test_writer &w, const scenario &sc, const std::string &path, bool *transcoding)
{
	std::shared_ptr<stream_properties> sp(new stream_properties);
	sp->video.codec_id = AV_CODEC_ID_H264;
	sp->video.pix_fmt = AV_PIX_FMT_YUV420P;
	sp->video.width = sp->video.height = 16;
	sp->video.time_base = sp->video.frame_rate = av_make_q(10, 1);
	sp->video.extradata.assign(SPS_PPS, SPS_PPS + sizeof(SPS_PPS));
	sp->audio.codec_id = sc.codec;
	sp->audio.sample_rate = sc.rate;
	sp->audio.channels = sc.channels;
	sp->audio.sample_fmt = sc.codec == AV_CODEC_ID_AAC ? AV_SAMPLE_FMT_FLTP : AV_SAMPLE_FMT_S16;
	sp->audio.time_base = av_make_q(1, sc.rate);
	sp->audio.bits_per_coded_sample = sc.codec == AV_CODEC_ID_AAC ? 0 : 8;	/* not set by the constructor */
	if (sc.codec == AV_CODEC_ID_AAC) sp->audio.extradata.assign(AAC_ASC, AAC_ASC + 2);

	bool ok = w.open(path, *sp) == 0;
	*transcoding = w.transcoding();

	std::vector<uint8_t> idr(IDR_HEAD, IDR_HEAD + sizeof(IDR_HEAD));
	idr.insert(idr.end(), 384, 0x80);	/* I_PCM samples */
	idr.push_back(0x80);			/* rbsp trailing bits */
	double pkt_sec = sc.pkt_samples / (double)sc.rate;
	int total = sc.audio_packets >= 0 ? sc.audio_packets : (int)((sc.duration - sc.audio_start) / pkt_sec);
	int apkts = 0;
	long sample = 0;

	for (int i = 0; i < (int)(sc.duration * 10) && ok; i++) {
		uint8_t p[] = { 0,0,0,1, 0x41, (uint8_t)(0x9a | (((i % 16) >> 3) & 1)), (uint8_t)(((i % 8) << 5) | 0x02), 0xa0 };
		ok &= w.write_packet(i == 0 ? make_packet(sp, &idr[0], idr.size(), AVMEDIA_TYPE_VIDEO, 0, true) :
		      make_packet(sp, p, sizeof(p), AVMEDIA_TYPE_VIDEO, i * 100000LL, false));
		for (; apkts < total && sc.audio_start + apkts * pkt_sec < (i + 1) * 0.1 && ok; apkts++) {
			double t = sc.audio_start + apkts * pkt_sec;
			if (sc.gap_end > sc.gap_start && t >= sc.gap_start && t < sc.gap_end)
				continue;
			int64_t us = (int64_t)(t * 1e6);
			std::vector<uint8_t> a(sc.pkt_samples * sc.channels);
			for (size_t k = 0; k < a.size(); k++, sample += (k % sc.channels == 0)) {
				int v = (int)(8000 * sin(2 * M_PI * 440 * sample / sc.rate));
				a[k] = sc.codec == AV_CODEC_ID_PCM_ALAW ? lin2alaw(v) : lin2ulaw(v);
			}
			if (sc.garbage && apkts % sc.garbage == sc.garbage - 1) {
				ok &= w.write_packet(make_packet(sp, NULL, 0, AVMEDIA_TYPE_AUDIO, us, true));
				ok &= w.write_packet(make_packet(sp, &a[0], 1, AVMEDIA_TYPE_AUDIO, us, true));
			}
			const uint8_t *src = &a[0];
			unsigned size = a.size();
			if (sc.codec == AV_CODEC_ID_AAC) {
				src = AAC_FRAME;
				size = sizeof(AAC_FRAME);
			}
			ok &= w.write_packet(make_packet(sp, src, size, AVMEDIA_TYPE_AUDIO, us, true));
		}
	}
	w.close();
	return ok;
}

/* Read-back: h264 + aac streams, duration, clean decode, monotonic dts */
static bool verify(const std::string &path, const scenario &sc)
{
	int exp_rate = sc.out_rate ? sc.out_rate : sc.rate;
	std::string s = probe(path, "-show_entries stream=codec_name,channels,sample_rate:format=duration -of flat");
	size_t d = s.find("format.duration=\"");
	double dur = d == std::string::npos ? 0 : atof(s.c_str() + d + 17);
	return has(s, "codec_name=\"h264\"") && has(s, "codec_name=\"aac\"") &&
	       has(s, "channels=" + std::to_string(sc.channels)) &&
	       has(s, "sample_rate=\"" + std::to_string(exp_rate) + "\"") &&
	       dur >= sc.min_dur && dur <= sc.max_dur && decodes_clean(path) && dts_monotonic(path);
}

int main(void)
{
	av_log_set_level(AV_LOG_ERROR);
	char tmpl[] = "/tmp/bc_audio_transcode_XXXXXX";
	if (!mkdtemp(tmpl)) {
		perror("mkdtemp");
		return 1;
	}
	tmp_dir = tmpl;
	const scenario cases[] = {
		{ "t1_pcma", AV_CODEC_ID_PCM_ALAW, 8000, 1, 0.0, 2.5, 160, 0, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		{ "t2_pcmu", AV_CODEC_ID_PCM_MULAW, 8000, 1, 0.0, 2.5, 160, 0, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		{ "t3_late", AV_CODEC_ID_PCM_ALAW, 8000, 1, 0.2, 2.5, 160, 0, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		{ "t4_aac", AV_CODEC_ID_AAC, 8000, 1, 0.0, 2.5, 1024, 0, 19, false, false, 2.0, 2.8, 0, 0, 0 },
		{ "t5_junk", AV_CODEC_ID_PCM_ALAW, 8000, 2, 0.0, 2.5, 160, 7, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		{ "t6b_single", AV_CODEC_ID_PCM_ALAW, 8000, 1, 0.0, 1.0, 160, 0, 1, true, false, 0.5, 1.5, 0, 0, 0 },
		{ "t7_stereo", AV_CODEC_ID_PCM_ALAW, 8000, 2, 0.0, 2.5, 160, 0, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		{ "t7_16k", AV_CODEC_ID_PCM_ALAW, 16000, 1, 0.0, 2.5, 320, 0, -1, true, true, 2.0, 2.8, 0, 0, 0 },
		/* 6 kHz is no AAC rate: the resampler converts to 7.35 kHz and must drain at close */
		{ "t7_6k", AV_CODEC_ID_PCM_ALAW, 6000, 1, 0.0, 2.5, 120, 0, -1, true, true, 2.0, 2.8, 7350, 0, 0 },
		/* audio vanishes for 3 s: the timeline must resynchronize after the gap */
		{ "t9_gap", AV_CODEC_ID_PCM_ALAW, 8000, 1, 0.0, 5.5, 160, 0, -1, true, true, 5.0, 6.0, 0, 1.0, 4.0 },
	};
	bool tc;

	for (const scenario &sc : cases) {
		test_writer w;
		std::string path = out_path(sc.name), n = sc.name;
		audio_err_logs = gap_warn_logs = 0;
		CHECK(record(w, sc, path, &tc) && tc == sc.transcode, (n + "-write").c_str());
		CHECK(sc.garbage ? audio_err_logs > 0 : audio_err_logs == 0, (n + "-decode-error-logs").c_str());
		CHECK(sc.gap_end > 0 ? gap_warn_logs >= 1 : gap_warn_logs == 0, (n + "-gap-logs").c_str());
		CHECK(verify(path, sc), (n + "-mp4").c_str());
		if (sc.rms) CHECK(audio_rms(path) > 1000, (n + "-audio-not-silent").c_str());
		if (sc.audio_start > 0 && sc.gap_end == 0) {
			/* AAC priming (1024 samples = 0.128 s) precedes the first audio */
			double st = atof(probe(path, "-select_streams a:0 -show_entries stream=start_time -of csv=p=0").c_str());
			CHECK(fabs(st + 0.128 - sc.audio_start) < 0.02, (n + "-av-sync").c_str());
		}
	}

	/* T6a: zero audio packets; T8: segment rotation and double close */
	{
		test_writer w;
		scenario sc = { "t6a_none", AV_CODEC_ID_PCM_MULAW, 8000, 1, 0.0, 1.0, 160, 0, 0, true, false, 0, 0, 0, 0, 0 };
		std::string path = out_path(sc.name);
		CHECK(record(w, sc, path, &tc) && tc, "t6a_none-write");
		CHECK(has(probe(path, "-show_entries stream=codec_name -of csv=p=0"), "h264") && decodes_clean(path), "t6a_none-mp4");

		bool all = true;
		for (int i = 0; i < 3; i++) {
			scenario s8 = { "t8", AV_CODEC_ID_PCM_ALAW, 8000, 1, 0.0, 1.0, 160, 0, -1, true, true, 0.8, 1.3, 0, 0, 0 };
			path = out_path("t8_" + std::to_string(i));
			audio_err_logs = 0;
			all &= record(w, s8, path, &tc) && tc && audio_err_logs == 0 && verify(path, s8) && audio_rms(path) > 1000;
		}
		w.close();
		w.close();
		CHECK(all, "t8-rotation-and-double-close");
	}

	for (const std::string &p : made) unlink(p.c_str());
	rmdir(tmp_dir.c_str());
	printf(failures ? "%d FAILURE(S)\n" : "AUDIO-TRANSCODE-ALL-PASS\n", failures);
	return failures != 0;
}
