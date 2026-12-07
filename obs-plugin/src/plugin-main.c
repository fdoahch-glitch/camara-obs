/*
Cámara OBS - fuente de OBS que recibe y controla la cámara de un celular Android.
GPL-2.0-or-later
*/

#include <obs-module.h>
#include <plugin-support.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

extern struct obs_source_info camara_source_info;

bool obs_module_load(void)
{
	obs_register_source(&camara_source_info);
	obs_log(LOG_INFO, "Cámara OBS cargado (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "Cámara OBS descargado");
}
