// Camera decoder adapted from ravensclawx/wup-cemu d709d34470550ab36eec5d7f8763a024daea299b.
#pragma once
#include <cstdint>
#include <vector>

// The real Wii U GamePad's camera arrives as H.264 (640x480, Main profile, CABAC; wupstream_camera() makes each frame
// an access unit with its own parameter sets). This decodes it with the same decoder Cemu uses for the Wii U's
// h264 library (ih264d), into NV12: the format the Wii U's camera library hands to games.
class DualscreenCameraDecoder
{
  public:
	DualscreenCameraDecoder();
	~DualscreenCameraDecoder();

	// one frame (Annex B); true if a picture came out of it
	bool Decode(const uint8_t* data, uint32_t length);

	// the last picture: NV12, rows of width bytes (the luma, then the interleaved chroma at half height)
	const std::vector<uint8_t>& GetNV12() const
	{
		return m_picture;
	}
	uint32_t GetWidth() const
	{
		return m_width;
	}
	uint32_t GetHeight() const
	{
		return m_height;
	}

  private:
	bool Create();
	void Destroy();
	bool SetDecodeMode(bool headerOnly);
	bool SetupBuffers();

	void* m_codecHandle = nullptr; // (ih264d's iv_obj_t)
	bool m_haveBuffers = false;
	std::vector<std::vector<uint8_t>> m_displayBuf;
	std::vector<uint8_t> m_picture;
	uint32_t m_width = 0, m_height = 0;
	uint32_t m_failures = 0;
};
