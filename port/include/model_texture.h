#ifndef PORT_MODEL_TEXTURE_H
#define PORT_MODEL_TEXTURE_H

#ifdef _WIN32
/* Native TIM upload and packet metadata. The PS1 packet stays unmodified. */
void port_model_texture_image(int model_id, int slot, const void *tim);
void port_field_texture_layout(int model_id, int slot, unsigned tpage, unsigned clut,
                               int u, int v, int strip);
void port_model_texture_packet(const void *packet, int model_id, int slot, const void *animations);
void port_battle_bg_texture_packet(const void *packet, int bbg_id, int slot, const void *animations);
void port_world_terrain_lod_packet(const void *packet, const unsigned int uv[3]);
int port_world_model_textures_enabled(void);
void port_world_model_texture_packet(const void *packet, int model_id, int slot);
int port_world_texture_dataset(void);
int port_world_texture_palette_frame(int animation);
int port_battle_texture_model_id(const void *model);
void port_model_texture_ot_clear(const void *ot);
#endif

#endif
