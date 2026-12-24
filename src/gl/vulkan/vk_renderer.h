/*
** vk_renderer.h
** Draws with Vulkan instead of OpenGL
**
**/

#ifndef __VK_RENDERER_H
#define __VK_RENDERER_H

//==========================================================================
//
// FVulkanRenderer
//
// The renderer works the same with OpenGL and Vulkan: gl_State, gl_RenderState
// and gl_Batch keep track of everything that a draw call needs, and where they
// would call OpenGL they call this instead when gl.vulkan is set.
//
// The picture is drawn into an image that's laid out like OpenGL's
// framebuffer, with the lowest line first. So all coordinates are the same as
// with OpenGL, and only Present has to turn it around.
//
// Everything is recorded into a command buffer that's sent to the card once
// per frame, or earlier if a result is needed. Each one has a number, and
// what was used by one may only be changed or deleted when it's done.
//
//==========================================================================

struct FVkImpl;

// The uniforms of the shaders. Must be the same as in shaders/vulkan/uniforms.inc.
struct FVkParams
{
	float fogcolor[4];
	float glowtop[4];
	float glowbottom[4];
	float texgennormal[4];		// sphere mapping if [3] isn't 0
	float camerapos[3];
	float desaturation;
	float dlightcolor[3];
	float timer;
	float colormapstart[3];
	int fogenabled;
	float colormaprange[3];
	int texturemode;
	float alphathreshold;
	int lightbase;
	int textured;
	int padding;
};

class FVulkanRenderer
{
	FVkImpl *d;

	FVulkanRenderer(FVkImpl *impl);
	~FVulkanRenderer();

public:
	enum EBufferKind { BUF_VERTEX, BUF_INDEX, NUM_BUFFERKINDS };
	enum { TEXTURE_UNITS = 2 };
	enum { SHADER_FIXED, SHADER_BURN };	// the ones for 2D that always exist

	FVkParams mParams;

	// Sets the global vk if it works.
	static bool Create(void *window, int width, int height, bool debug);
	static void Destroy();

	// Frames
	void SetVSync(bool on);
	void Present(bool finish);
	void Submit();
	void Clear(int buffers);
	void ReadPixels(int x, int y, int w, int h, unsigned char *rgb);

	// Textures. These work like the OpenGL functions, but with the texture unit as a parameter.
	unsigned int GenTexture();
	void DeleteTexture(unsigned int id);
	void BindTexture(int unit, unsigned int id);
	void TexImage(int unit, int w, int h, bool mipmap, bool alphaonly, const void *data);
	void TexSubImage(int unit, int x, int y, int w, int h, const void *data);
	void TexParameter(int unit, int parameter, int value);
	void CopyScreen(int unit, int x, int y, int w, int h);
	int MaxTextureSize() const;

	// Buffers that stay mapped. The old one goes back to the pool when the card is done with it.
	unsigned int NewStreamBuffer(EBufferKind kind, unsigned int size, unsigned int oldbuffer, char *&map);
	// Buffers on the card
	unsigned int CreateBuffer(EBufferKind kind, unsigned int size);
	void UpdateBuffer(unsigned int id, unsigned int offset, unsigned int size, const void *data);
	void DeleteBuffer(unsigned int id);
	// Space for the lights of one view, 4 floats each. The shaders use the last one.
	float *NewLights(unsigned int count);

	// Shaders. source is OpenGL's version of GLSL. Returns -1 if it doesn't compile.
	int CompileShader(const char *name, const char *defines, const char *source);
	void SetShader(int index);

	// Drawing. Each range is a number of indices and the offset of the first one in bytes.
	void SetBlend(int src, int dst, int equation, int alphafunc);
	void Draw(int primtype, unsigned int vertexbuffer, unsigned int indexbuffer, const int *counts, const void *const *offsets, unsigned int ranges);

	// Occlusion queries
	unsigned int GenQuery();
	void BeginQuery(unsigned int id);
	void EndQuery(unsigned int id);
	bool QueryReady(unsigned int id);
	unsigned int GetQuery(unsigned int id);
};

extern FVulkanRenderer *vk;

#endif
