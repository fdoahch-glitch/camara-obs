/*
Fuente "Cámara del celular": se conecta por TCP a la app Android, le pide video
H.265/H.264, lo decodifica con FFmpeg (el de OBS) y lo entrega como video asíncrono.
Todo el control (resolución, zoom, No molestar, etc.) se hace desde las propiedades.
Protocolo: ver docs/PROTOCOL.md
*/

#include <obs-module.h>
#include <util/platform.h>
#include <media-io/video-io.h>
#include <plugin-support.h>

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
typedef CRITICAL_SECTION mtx_t_;
typedef HANDLE thr_t_;
#else
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define sock_close close
typedef pthread_mutex_t mtx_t_;
typedef pthread_t thr_t_;
#endif

#define T_VIDEO 1
#define T_CONTROL 2
#define T_INFO 3
#define F_CONFIG 1
#define MAX_PACKET (32 * 1024 * 1024)

/* ---------- utilidades de hilo/mutex ---------- */
#ifdef _WIN32
static void mtx_init_(mtx_t_ *m) { InitializeCriticalSection(m); }
static void mtx_destroy_(mtx_t_ *m) { DeleteCriticalSection(m); }
static void mtx_lock_(mtx_t_ *m) { EnterCriticalSection(m); }
static void mtx_unlock_(mtx_t_ *m) { LeaveCriticalSection(m); }
#else
static void mtx_init_(mtx_t_ *m) { pthread_mutex_init(m, NULL); }
static void mtx_destroy_(mtx_t_ *m) { pthread_mutex_destroy(m); }
static void mtx_lock_(mtx_t_ *m) { pthread_mutex_lock(m); }
static void mtx_unlock_(mtx_t_ *m) { pthread_mutex_unlock(m); }
#endif

/* ---------- configuración ---------- */
struct cfg {
	char ip[128];
	int port;
	char codec[8];
	int w, h, fps, mbps;
	char camera[16];
	double zoom;
	bool torch;
	int exposure;
	bool af;
	double focus;
	bool dnd;
};

struct cam {
	obs_source_t *src;
	mtx_t_ mtx;
	thr_t_ thread;
	bool thread_on;
	volatile bool stop;
	volatile bool reconnect;
	bool shown, keepalive;
	struct cfg cfg; /* protegido por mtx */
	unsigned ver;   /* sube con cada cambio de cfg */
	char status[200];

	/* solo hilo de red */
	AVCodecContext *ctx;
	AVPacket *pkt;
	AVFrame *frame;
	char dec_codec[8];
	uint8_t *buf;
	size_t buf_cap;
};

static void set_status(struct cam *c, const char *fmt, ...)
{
	va_list ap;
	mtx_lock_(&c->mtx);
	va_start(ap, fmt);
	vsnprintf(c->status, sizeof(c->status), fmt, ap);
	va_end(ap);
	mtx_unlock_(&c->mtx);
}

static void sanitize(char *s)
{
	char *o = s;
	for (; *s; s++)
		if ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || *s == '_')
			*o++ = *s;
	*o = 0;
}

static void read_cfg(obs_data_t *s, struct cfg *g)
{
	memset(g, 0, sizeof(*g));
	snprintf(g->ip, sizeof(g->ip), "%s", obs_data_get_string(s, "ip"));
	/* quita espacios */
	char *p = g->ip;
	while (*p == ' ')
		p++;
	memmove(g->ip, p, strlen(p) + 1);
	for (size_t n = strlen(g->ip); n > 0 && g->ip[n - 1] == ' '; n--)
		g->ip[n - 1] = 0;
	g->port = (int)obs_data_get_int(s, "port");
	snprintf(g->codec, sizeof(g->codec), "%s", obs_data_get_string(s, "codec"));
	if (strcmp(g->codec, "h264") != 0)
		snprintf(g->codec, sizeof(g->codec), "hevc");
	g->w = 1920;
	g->h = 1080;
	int w = 0, h = 0;
	if (sscanf(obs_data_get_string(s, "size"), "%d%*[xX]%d", &w, &h) == 2 && w > 0 && h > 0) {
		g->w = w;
		g->h = h;
	}
	g->fps = (int)obs_data_get_int(s, "fps");
	g->mbps = (int)obs_data_get_int(s, "mbps");
	snprintf(g->camera, sizeof(g->camera), "%s", obs_data_get_string(s, "camera"));
	sanitize(g->camera);
	g->zoom = obs_data_get_double(s, "zoom");
	g->torch = obs_data_get_bool(s, "torch");
	g->exposure = (int)obs_data_get_int(s, "exposure");
	g->af = obs_data_get_bool(s, "af");
	g->focus = obs_data_get_double(s, "focus");
	g->dnd = obs_data_get_bool(s, "dnd");
}

/* ---------- red ---------- */
static bool net_init_done;
static void net_init(void)
{
#ifdef _WIN32
	if (!net_init_done) {
		WSADATA d;
		WSAStartup(MAKEWORD(2, 2), &d);
	}
#endif
	net_init_done = true;
}

static sock_t connect_to(const char *ip, int port, int timeout_ms, volatile bool *stop)
{
	char ps[16];
	snprintf(ps, sizeof(ps), "%d", port);
	struct addrinfo hints, *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(ip, ps, &hints, &res) != 0 || !res)
		return SOCK_BAD;
	sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (s == SOCK_BAD) {
		freeaddrinfo(res);
		return SOCK_BAD;
	}
#ifdef _WIN32
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
#else
	fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
	connect(s, res->ai_addr, (int)res->ai_addrlen);
	freeaddrinfo(res);
	int waited = 0;
	bool ok = false;
	while (waited < timeout_ms && !*stop) {
		fd_set w, e;
		FD_ZERO(&w);
		FD_ZERO(&e);
		FD_SET(s, &w);
		FD_SET(s, &e);
		struct timeval tv = {0, 100000};
		int r = select((int)s + 1, NULL, &w, &e, &tv);
		if (r > 0) {
			ok = FD_ISSET(s, &w) && !FD_ISSET(s, &e);
			if (ok) {
				int err = 0;
				socklen_t l = sizeof(err);
				getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &l);
				ok = err == 0;
			}
			break;
		}
		waited += 100;
	}
	if (!ok) {
		sock_close(s);
		return SOCK_BAD;
	}
#ifdef _WIN32
	nb = 0;
	ioctlsocket(s, FIONBIO, &nb);
	DWORD to = 200;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
#else
	fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) & ~O_NONBLOCK);
	struct timeval to = {0, 200000};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));
#endif
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
	return s;
}

static bool send_all(sock_t s, const uint8_t *d, size_t n)
{
	while (n) {
		int r = send(s, (const char *)d, (int)n, 0);
		if (r <= 0)
			return false;
		d += r;
		n -= (size_t)r;
	}
	return true;
}

static bool send_ctrl(sock_t s, const char *json)
{
	size_t n = strlen(json);
	uint8_t h[6] = {T_CONTROL, 0, (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
	return send_all(s, h, 6) && send_all(s, (const uint8_t *)json, n);
}

/* 1 = ok, 0 = sin datos (tiempo de espera, solo si idle_ok y nada leído), -1 = error/cierre */
static int recv_exact(sock_t s, uint8_t *b, size_t n, bool idle_ok, volatile bool *stop)
{
	size_t got = 0;
	while (got < n) {
		if (*stop)
			return -1;
		int r = recv(s, (char *)b + got, (int)(n - got), 0);
		if (r > 0) {
			got += (size_t)r;
			continue;
		}
		if (r == 0)
			return -1;
#ifdef _WIN32
		int e = WSAGetLastError();
		bool timeout = e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
#else
		bool timeout = errno == EAGAIN || errno == EWOULDBLOCK;
#endif
		if (!timeout)
			return -1;
		if (got == 0 && idle_ok)
			return 0;
	}
	return 1;
}

/* ---------- decodificador ---------- */
static void dec_close(struct cam *c)
{
	if (c->ctx)
		avcodec_free_context(&c->ctx);
	c->dec_codec[0] = 0;
}

static bool dec_open(struct cam *c, const char *codec)
{
	dec_close(c);
	const AVCodec *cd = avcodec_find_decoder(strcmp(codec, "h264") == 0 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC);
	if (!cd) {
		set_status(c, "Error: OBS no trae decodificador %s", codec);
		return false;
	}
	c->ctx = avcodec_alloc_context3(cd);
	c->ctx->thread_count = 4;
	c->ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
	c->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
	if (avcodec_open2(c->ctx, cd, NULL) < 0) {
		avcodec_free_context(&c->ctx);
		set_status(c, "Error: no se pudo abrir el decodificador %s", codec);
		return false;
	}
	snprintf(c->dec_codec, sizeof(c->dec_codec), "%s", codec);
	return true;
}

static void output_frame(struct cam *c, AVFrame *f)
{
	struct obs_source_frame o;
	memset(&o, 0, sizeof(o));
	if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P)
		o.format = VIDEO_FORMAT_I420;
	else if (f->format == AV_PIX_FMT_NV12)
		o.format = VIDEO_FORMAT_NV12;
	else
		return;
	o.width = (uint32_t)f->width;
	o.height = (uint32_t)f->height;
	for (int i = 0; i < 3; i++) {
		o.data[i] = f->data[i];
		o.linesize[i] = (uint32_t)(f->linesize[i] > 0 ? f->linesize[i] : 0);
	}
	o.timestamp = os_gettime_ns();
	o.full_range = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
	video_format_get_parameters_for_format(VIDEO_CS_709, o.full_range ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL,
					       o.format, o.color_matrix, o.color_range_min, o.color_range_max);
	obs_source_output_video(c->src, &o);
}

static void decode(struct cam *c, uint8_t *data, int size)
{
	if (!c->ctx)
		return;
	c->pkt->data = data;
	c->pkt->size = size;
	if (avcodec_send_packet(c->ctx, c->pkt) < 0)
		return;
	while (avcodec_receive_frame(c->ctx, c->frame) == 0) {
		output_frame(c, c->frame);
		av_frame_unref(c->frame);
	}
}

/* ---------- comandos ---------- */
static void send_start(struct cam *c, sock_t s, const struct cfg *g)
{
	char j[384];
	snprintf(j, sizeof(j),
		 "{\"cmd\":\"start\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,\"fps\":%d,\"bitrate\":%d,\"camera\":\"%s\"}",
		 g->codec, g->w, g->h, g->fps, g->mbps * 1000000, g->camera);
	send_ctrl(s, j);
	dec_close(c); /* se reabre con el códec que confirme "started" */
	set_status(c, "Pidiendo %dx%d %s a %d fps...", g->w, g->h, g->codec, g->fps);
}

static void send_set(sock_t s, const struct cfg *g)
{
	char j[256];
	snprintf(j, sizeof(j),
		 "{\"cmd\":\"set\",\"zoom\":%.2f,\"torch\":%s,\"exposureComp\":%d,\"autoFocus\":%s,\"focusDistance\":%.2f}",
		 g->zoom < 1.0 ? 1.0 : g->zoom, g->torch ? "true" : "false", g->exposure, g->af ? "true" : "false",
		 g->focus);
	send_ctrl(s, j);
}

static void send_dnd(sock_t s, bool on)
{
	send_ctrl(s, on ? "{\"cmd\":\"dnd\",\"on\":true}" : "{\"cmd\":\"dnd\",\"on\":false}");
}

static void handle_info(struct cam *c, const uint8_t *p, size_t n, char *cur_codec)
{
	char *txt = bzalloc(n + 1);
	memcpy(txt, p, n);
	obs_data_t *d = obs_data_create_from_json(txt);
	bfree(txt);
	if (!d)
		return;
	const char *ev = obs_data_get_string(d, "event");
	if (strcmp(ev, "info") == 0) {
		set_status(c, "Conectado a %s", obs_data_get_string(d, "model"));
	} else if (strcmp(ev, "started") == 0) {
		const char *cd = obs_data_get_string(d, "codec");
		snprintf(cur_codec, 8, "%s", cd);
		set_status(c, "Transmitiendo %dx%d %s %d fps", (int)obs_data_get_int(d, "width"),
			   (int)obs_data_get_int(d, "height"), cd, (int)obs_data_get_int(d, "fps"));
	} else if (strcmp(ev, "error") == 0) {
		set_status(c, "Error del celular: %s", obs_data_get_string(d, "msg"));
	} else if (strcmp(ev, "dnd") == 0) {
		if (!obs_data_get_bool(d, "granted"))
			set_status(c, "Falta permiso de No molestar: concédelo en la app");
	}
	obs_data_release(d);
}

static bool start_changed(const struct cfg *a, const struct cfg *b)
{
	return strcmp(a->codec, b->codec) || a->w != b->w || a->h != b->h || a->fps != b->fps ||
	       a->mbps != b->mbps || strcmp(a->camera, b->camera);
}

/* ---------- sesión ---------- */
static void session(struct cam *c, sock_t s, struct cfg *sent)
{
	char cur_codec[8];
	unsigned sent_ver;
	snprintf(cur_codec, sizeof(cur_codec), "%s", sent->codec);

	mtx_lock_(&c->mtx);
	*sent = c->cfg;
	sent_ver = c->ver;
	mtx_unlock_(&c->mtx);

	if (sent->dnd)
		send_dnd(s, true);
	send_start(c, s, sent);
	send_set(s, sent);
	snprintf(cur_codec, sizeof(cur_codec), "%s", sent->codec);

	uint64_t last_video = os_gettime_ns();
	for (;;) {
		if (c->stop || c->reconnect)
			break;

		/* ¿cambió la configuración? */
		mtx_lock_(&c->mtx);
		unsigned v = c->ver;
		struct cfg now = c->cfg;
		mtx_unlock_(&c->mtx);
		if (v != sent_ver) {
			if (strcmp(now.ip, sent->ip) || now.port != sent->port)
				break; /* reconectar a otra dirección */
			if (now.dnd != sent->dnd)
				send_dnd(s, now.dnd);
			if (start_changed(sent, &now)) {
				send_start(c, s, &now);
				snprintf(cur_codec, sizeof(cur_codec), "%s", now.codec);
				send_set(s, &now);
			} else {
				send_set(s, &now);
			}
			*sent = now;
			sent_ver = v;
		}

		uint8_t h[6];
		int r = recv_exact(s, h, 6, true, &c->stop);
		if (r < 0)
			break;
		if (r == 0) {
			if (os_gettime_ns() - last_video > 8000000000ULL)
				last_video = os_gettime_ns();
			continue;
		}
		uint32_t len = ((uint32_t)h[2] << 24) | ((uint32_t)h[3] << 16) | ((uint32_t)h[4] << 8) | h[5];
		if (len > MAX_PACKET)
			break;
		size_t need = (size_t)len + AV_INPUT_BUFFER_PADDING_SIZE;
		if (need > c->buf_cap) {
			c->buf = brealloc(c->buf, need);
			c->buf_cap = need;
		}
		if (len && recv_exact(s, c->buf, len, false, &c->stop) < 0)
			break;
		memset(c->buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);

		if (h[0] == T_INFO) {
			handle_info(c, c->buf, len, cur_codec);
		} else if (h[0] == T_VIDEO && len > 8) {
			last_video = os_gettime_ns();
			if (!c->ctx || strcmp(c->dec_codec, cur_codec) != 0) {
				if (!dec_open(c, cur_codec))
					continue;
			}
			decode(c, c->buf + 8, (int)len - 8);
		}
	}

	/* al salir se pide detener y restaurar No molestar (la app lo hace al desconectar) */
	send_ctrl(s, "{\"cmd\":\"stop\"}");
	dec_close(c);
}

#ifdef _WIN32
static DWORD WINAPI net_thread(LPVOID p)
#else
static void *net_thread(void *p)
#endif
{
	struct cam *c = p;
	net_init();
	c->pkt = av_packet_alloc();
	c->frame = av_frame_alloc();
	while (!c->stop) {
		struct cfg g;
		mtx_lock_(&c->mtx);
		g = c->cfg;
		mtx_unlock_(&c->mtx);
		c->reconnect = false;

		if (!g.ip[0]) {
			set_status(c, "Escribe la IP del celular");
			os_sleep_ms(300);
			continue;
		}
		set_status(c, "Conectando a %s:%d ...", g.ip, g.port);
		sock_t s = connect_to(g.ip, g.port, 3000, &c->stop);
		if (s == SOCK_BAD) {
			set_status(c, "Sin conexión con %s:%d (¿app iniciada? ¿misma red?). Reintentando...", g.ip,
				   g.port);
			for (int i = 0; i < 15 && !c->stop && !c->reconnect; i++)
				os_sleep_ms(100);
			continue;
		}
		struct cfg sent = g;
		session(c, s, &sent);
		sock_close(s);
		if (!c->stop && !c->reconnect) {
			set_status(c, "Desconectado. Reintentando...");
			for (int i = 0; i < 10 && !c->stop && !c->reconnect; i++)
				os_sleep_ms(100);
		}
	}
	dec_close(c);
	av_packet_free(&c->pkt);
	av_frame_free(&c->frame);
	obs_source_output_video(c->src, NULL);
#ifdef _WIN32
	return 0;
#else
	return NULL;
#endif
}

static void thread_start(struct cam *c)
{
	if (c->thread_on)
		return;
	c->stop = false;
#ifdef _WIN32
	c->thread = CreateThread(NULL, 0, net_thread, c, 0, NULL);
	c->thread_on = c->thread != NULL;
#else
	c->thread_on = pthread_create(&c->thread, NULL, net_thread, c) == 0;
#endif
}

static void thread_stop(struct cam *c)
{
	if (!c->thread_on)
		return;
	c->stop = true;
#ifdef _WIN32
	WaitForSingleObject(c->thread, 5000);
	CloseHandle(c->thread);
#else
	pthread_join(c->thread, NULL);
#endif
	c->thread_on = false;
	set_status(c, "Desconectado");
}

static void refresh_thread(struct cam *c)
{
	if (c->shown || c->keepalive)
		thread_start(c);
	else
		thread_stop(c);
}

/* ---------- fuente ---------- */
static const char *cam_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("CamaraObs");
}

static void cam_defaults(obs_data_t *s)
{
	obs_data_set_default_string(s, "ip", "192.168.42.129");
	obs_data_set_default_int(s, "port", 5555);
	obs_data_set_default_string(s, "codec", "hevc");
	obs_data_set_default_string(s, "size", "3840x2160");
	obs_data_set_default_int(s, "fps", 30);
	obs_data_set_default_int(s, "mbps", 40);
	obs_data_set_default_string(s, "camera", "");
	obs_data_set_default_double(s, "zoom", 1.0);
	obs_data_set_default_bool(s, "torch", false);
	obs_data_set_default_int(s, "exposure", 0);
	obs_data_set_default_bool(s, "af", true);
	obs_data_set_default_double(s, "focus", 0.0);
	obs_data_set_default_bool(s, "dnd", true);
	obs_data_set_default_bool(s, "keepalive", false);
}

static void cam_update(void *data, obs_data_t *s)
{
	struct cam *c = data;
	struct cfg g;
	read_cfg(s, &g);
	mtx_lock_(&c->mtx);
	c->cfg = g;
	c->ver++;
	c->keepalive = obs_data_get_bool(s, "keepalive");
	mtx_unlock_(&c->mtx);
	refresh_thread(c);
}

static void *cam_create(obs_data_t *settings, obs_source_t *source)
{
	struct cam *c = bzalloc(sizeof(*c));
	c->src = source;
	mtx_init_(&c->mtx);
	snprintf(c->status, sizeof(c->status), "Desconectado");
	cam_update(c, settings);
	return c;
}

static void cam_destroy(void *data)
{
	struct cam *c = data;
	thread_stop(c);
	bfree(c->buf);
	mtx_destroy_(&c->mtx);
	bfree(c);
}

static void cam_show(void *data)
{
	struct cam *c = data;
	c->shown = true;
	refresh_thread(c);
}

static void cam_hide(void *data)
{
	struct cam *c = data;
	c->shown = false;
	refresh_thread(c);
}

static bool reconnect_clicked(obs_properties_t *props, obs_property_t *prop, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(prop);
	struct cam *c = data;
	c->reconnect = true;
	return false;
}

static obs_properties_t *cam_props(void *data)
{
	struct cam *c = data;
	obs_properties_t *p = obs_properties_create();
	char st[200];
	mtx_lock_(&c->mtx);
	snprintf(st, sizeof(st), "%s", c->status);
	mtx_unlock_(&c->mtx);
	obs_properties_add_text(p, "status_info", st, OBS_TEXT_INFO);

	obs_properties_add_text(p, "ip", obs_module_text("Ip"), OBS_TEXT_DEFAULT);
	obs_properties_add_int(p, "port", obs_module_text("Port"), 1, 65535, 1);

	obs_property_t *l = obs_properties_add_list(p, "codec", obs_module_text("Codec"), OBS_COMBO_TYPE_LIST,
						    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(l, "H.265 (HEVC)", "hevc");
	obs_property_list_add_string(l, "H.264", "h264");

	l = obs_properties_add_list(p, "size", obs_module_text("Size"), OBS_COMBO_TYPE_EDITABLE,
				    OBS_COMBO_FORMAT_STRING);
	const char *sizes[] = {"3840x2160", "2560x1440", "1920x1080", "1280x720"};
	for (int i = 0; i < 4; i++)
		obs_property_list_add_string(l, sizes[i], sizes[i]);

	l = obs_properties_add_list(p, "fps", obs_module_text("Fps"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	int fpss[] = {24, 30, 60};
	for (int i = 0; i < 3; i++) {
		char t[8];
		snprintf(t, sizeof(t), "%d", fpss[i]);
		obs_property_list_add_int(l, t, fpss[i]);
	}
	obs_properties_add_int(p, "mbps", obs_module_text("Mbps"), 2, 200, 1);
	obs_properties_add_text(p, "camera", obs_module_text("Camera"), OBS_TEXT_DEFAULT);
	obs_properties_add_float_slider(p, "zoom", obs_module_text("Zoom"), 1.0, 10.0, 0.1);
	obs_properties_add_int_slider(p, "exposure", obs_module_text("Exposure"), -12, 12, 1);
	obs_properties_add_bool(p, "af", obs_module_text("AutoFocus"));
	obs_properties_add_float_slider(p, "focus", obs_module_text("FocusDistance"), 0.0, 10.0, 0.1);
	obs_properties_add_bool(p, "torch", obs_module_text("Torch"));
	obs_properties_add_bool(p, "dnd", obs_module_text("Dnd"));
	obs_properties_add_bool(p, "keepalive", obs_module_text("KeepAlive"));
	obs_properties_add_button(p, "reconnect", obs_module_text("Reconnect"), reconnect_clicked);
	return p;
}

struct obs_source_info camara_source_info = {
	.id = "camara_obs_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = cam_name,
	.create = cam_create,
	.destroy = cam_destroy,
	.update = cam_update,
	.show = cam_show,
	.hide = cam_hide,
	.get_defaults = cam_defaults,
	.get_properties = cam_props,
	.icon_type = OBS_ICON_TYPE_CAMERA,
};
