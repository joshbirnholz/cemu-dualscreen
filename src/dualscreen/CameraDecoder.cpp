// Camera decoder adapted from ravensclawx/wup-cemu d709d34470550ab36eec5d7f8763a024daea299b.
#include "CameraDecoder.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <malloc.h>
#endif

extern "C"
{
#include "../../dependencies/ih264d/common/ih264_typedefs.h"
#include "../../dependencies/ih264d/decoder/ih264d.h"
};

namespace
{
	void* AlignedAlloc(void* ctxt, WORD32 alignment, WORD32 size)
	{
#ifdef _WIN32
		return _aligned_malloc(size, alignment);
#else
		alignment = std::max<WORD32>(alignment, static_cast<WORD32>(sizeof(void*)));
		// (a power of two at least as large)
		alignment--;
		alignment |= alignment >> 1;
		alignment |= alignment >> 2;
		alignment |= alignment >> 4;
		alignment |= alignment >> 8;
		alignment |= alignment >> 16;
		alignment++;
		void* p = nullptr;
		if (posix_memalign(&p, alignment, size) != 0)
			return nullptr;
		return p;
#endif
	}

	void AlignedFree(void* ctxt, void* buf)
	{
#ifdef _WIN32
		_aligned_free(buf);
#else
		free(buf);
#endif
	}
} // namespace

DualscreenCameraDecoder::DualscreenCameraDecoder() = default;

DualscreenCameraDecoder::~DualscreenCameraDecoder()
{
	Destroy();
}

bool DualscreenCameraDecoder::Create()
{
	ih264d_create_ip_t createIp{};
	ih264d_create_op_t createOp{};
	createIp.s_ivd_create_ip_t.u4_size = sizeof(ih264d_create_ip_t);
	createIp.s_ivd_create_ip_t.e_cmd = IVD_CMD_CREATE;
	createIp.s_ivd_create_ip_t.u4_share_disp_buf = 1;
	createIp.s_ivd_create_ip_t.e_output_format = IV_YUV_420SP_UV;
	createIp.s_ivd_create_ip_t.pf_aligned_alloc = AlignedAlloc;
	createIp.s_ivd_create_ip_t.pf_aligned_free = AlignedFree;
	createIp.s_ivd_create_ip_t.pv_mem_ctxt = nullptr;
	createOp.s_ivd_create_op_t.u4_size = sizeof(ih264d_create_op_t);
	if (ih264d_api_function(nullptr, &createIp, &createOp) != IV_SUCCESS)
		return false;
	iv_obj_t* codec = (iv_obj_t*)createOp.s_ivd_create_op_t.pv_handle;
	codec->pv_fxns = (void*)&ih264d_api_function;
	codec->u4_size = sizeof(iv_obj_t);
	m_codecHandle = codec;

	ih264d_ctl_set_num_cores_ip_t coresIp{};
	ih264d_ctl_set_num_cores_op_t coresOp{};
	coresIp.e_cmd = IVD_CMD_VIDEO_CTL;
	coresIp.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_NUM_CORES;
	coresIp.u4_num_cores = 1;
	coresIp.u4_size = sizeof(coresIp);
	coresOp.u4_size = sizeof(coresOp);
	ih264d_api_function((iv_obj_t*)m_codecHandle, &coresIp, &coresOp);

	m_haveBuffers = false;
	return SetDecodeMode(true);
}

void DualscreenCameraDecoder::Destroy()
{
	if (!m_codecHandle)
		return;
	ih264d_delete_ip_t deleteIp{};
	ih264d_delete_op_t deleteOp{};
	deleteIp.s_ivd_delete_ip_t.u4_size = sizeof(ih264d_delete_ip_t);
	deleteIp.s_ivd_delete_ip_t.e_cmd = IVD_CMD_DELETE;
	deleteOp.s_ivd_delete_op_t.u4_size = sizeof(ih264d_delete_op_t);
	ih264d_api_function((iv_obj_t*)m_codecHandle, &deleteIp, &deleteOp);
	m_codecHandle = nullptr;
	m_displayBuf.clear();
	m_haveBuffers = false;
}

bool DualscreenCameraDecoder::SetDecodeMode(bool headerOnly)
{
	ih264d_ctl_set_config_ip_t ctlIp{};
	ih264d_ctl_set_config_op_t ctlOp{};
	ivd_ctl_set_config_ip_t* ip = &ctlIp.s_ivd_ctl_set_config_ip_t;
	ivd_ctl_set_config_op_t* op = &ctlOp.s_ivd_ctl_set_config_op_t;
	ip->u4_disp_wd = 0;
	ip->e_frm_skip_mode = IVD_SKIP_NONE;
	ip->e_frm_out_mode = IVD_DECODE_FRAME_OUT; // every frame out as soon as it is decoded (no reordering: P frames only)
	ip->e_vid_dec_mode = headerOnly ? IVD_DECODE_HEADER : IVD_DECODE_FRAME;
	ip->e_cmd = IVD_CMD_VIDEO_CTL;
	ip->e_sub_cmd = IVD_CMD_CTL_SETPARAMS;
	ip->u4_size = sizeof(ih264d_ctl_set_config_ip_t);
	op->u4_size = sizeof(ih264d_ctl_set_config_op_t);
	return ih264d_api_function((iv_obj_t*)m_codecHandle, &ctlIp, &ctlOp) == IV_SUCCESS;
}

bool DualscreenCameraDecoder::SetupBuffers()
{
	ivd_ctl_getbufinfo_ip_t infoIp{};
	ivd_ctl_getbufinfo_op_t infoOp{};
	infoIp.e_cmd = IVD_CMD_VIDEO_CTL;
	infoIp.e_sub_cmd = IVD_CMD_CTL_GETBUFINFO;
	infoIp.u4_size = sizeof(infoIp);
	infoOp.u4_size = sizeof(infoOp);
	if (ih264d_api_function((iv_obj_t*)m_codecHandle, &infoIp, &infoOp) != IV_SUCCESS || infoOp.u4_num_disp_bufs == 0 ||
        infoOp.u4_num_disp_bufs > sizeof(ivd_set_display_frame_ip_t{}.s_disp_buffer)/sizeof(ivd_out_bufdesc_t) ||
        infoOp.u4_min_out_buf_size[0]>1024*1024 || infoOp.u4_min_out_buf_size[1]>1024*1024)
		return false;

	m_displayBuf.clear();
	ivd_set_display_frame_ip_t setIp{};
	ivd_set_display_frame_op_t setOp{};
	setIp.e_cmd = IVD_CMD_SET_DISPLAY_FRAME;
	setIp.u4_size = sizeof(setIp);
	setOp.u4_size = sizeof(setOp);
	setIp.num_disp_bufs = infoOp.u4_num_disp_bufs;
	for (uint32_t i = 0; i < infoOp.u4_num_disp_bufs; i++)
	{
		auto& buf = m_displayBuf.emplace_back();
		buf.resize(infoOp.u4_min_out_buf_size[0] + infoOp.u4_min_out_buf_size[1]);
		setIp.s_disp_buffer[i].u4_num_bufs = 2;
		setIp.s_disp_buffer[i].u4_min_out_buf_size[0] = infoOp.u4_min_out_buf_size[0];
		setIp.s_disp_buffer[i].u4_min_out_buf_size[1] = infoOp.u4_min_out_buf_size[1];
		setIp.s_disp_buffer[i].pu1_bufs[0] = buf.data();
		setIp.s_disp_buffer[i].pu1_bufs[1] = buf.data() + infoOp.u4_min_out_buf_size[0];
	}
	if (ih264d_api_function((iv_obj_t*)m_codecHandle, &setIp, &setOp) != IV_SUCCESS)
		return false;
	for (uint32_t i = 0; i < infoOp.u4_num_disp_bufs; i++)
	{
		ivd_rel_display_frame_ip_t relIp{};
		ivd_rel_display_frame_op_t relOp{};
		relIp.e_cmd = IVD_CMD_REL_DISPLAY_FRAME;
		relIp.u4_size = sizeof(relIp);
		relOp.u4_size = sizeof(relOp);
		relIp.u4_disp_buf_id = i;
		ih264d_api_function((iv_obj_t*)m_codecHandle, &relIp, &relOp);
	}
	return true;
}

bool DualscreenCameraDecoder::Decode(const uint8_t* data, uint32_t length)
{
	if (!m_codecHandle && !Create())
		return false;

	if (!m_haveBuffers)
	{
		// the picture's size from the parameter sets, then the decoder's buffers for it
		ivd_video_decode_ip_t decIp{};
		ivd_video_decode_op_t decOp{};
		decIp.u4_size = sizeof(decIp);
		decOp.u4_size = sizeof(decOp);
		decIp.e_cmd = IVD_CMD_VIDEO_DECODE;
		decIp.pv_stream_buffer = (void*)data;
		decIp.u4_num_Bytes = length;
		if (ih264d_api_function((iv_obj_t*)m_codecHandle, &decIp, &decOp) != IV_SUCCESS || decOp.u4_pic_wd != 640 || decOp.u4_pic_ht != 480)
			return false;
		if (!SetDecodeMode(false) || !SetupBuffers())
		{
			Destroy();
			return false;
		}
		m_haveBuffers = true;
	}

	bool gotPicture = false;
	uint32_t offset = 0;
	while (offset < length)
	{
		ivd_video_decode_ip_t decIp{};
		ivd_video_decode_op_t decOp{};
		decIp.u4_size = sizeof(decIp);
		decOp.u4_size = sizeof(decOp);
		decIp.e_cmd = IVD_CMD_VIDEO_DECODE;
		decIp.pv_stream_buffer = (void*)(data + offset);
		decIp.u4_num_Bytes = length - offset;
		const IV_API_CALL_STATUS_T status = ih264d_api_function((iv_obj_t*)m_codecHandle, &decIp, &decOp);
		if (status != IV_SUCCESS)
		{
			// a broken frame: the next keyframe repairs it (wupstream passes on only whole runs); start the decoder
			// over if it keeps failing
			if ((decOp.u4_error_code & 0xFF) == IVD_RES_CHANGED || ++m_failures > 30)
			{
				Destroy();
				m_failures = 0;
			}
			return gotPicture;
		}
		m_failures = 0;
		if (decOp.u4_output_present)
		{
			const auto& frm = decOp.s_disp_frm_buf;
			m_width = frm.u4_y_wd;
			m_height = frm.u4_y_ht;
			m_picture.resize(m_width * m_height * 3 / 2);
			const uint8_t* y = (const uint8_t*)frm.pv_y_buf;
			const uint8_t* uv = (const uint8_t*)frm.pv_u_buf;
			for (uint32_t row = 0; row < m_height; row++)
				memcpy(m_picture.data() + row * m_width, y + row * frm.u4_y_strd, m_width);
			for (uint32_t row = 0; row < m_height / 2; row++)
				memcpy(m_picture.data() + (m_height + row) * m_width, uv + row * frm.u4_u_strd, m_width);
			gotPicture = true;

			ivd_rel_display_frame_ip_t relIp{};
			ivd_rel_display_frame_op_t relOp{};
			relIp.e_cmd = IVD_CMD_REL_DISPLAY_FRAME;
			relIp.u4_size = sizeof(relIp);
			relOp.u4_size = sizeof(relOp);
			relIp.u4_disp_buf_id = decOp.u4_disp_buf_id;
			ih264d_api_function((iv_obj_t*)m_codecHandle, &relIp, &relOp);
		}
		if (decOp.u4_num_bytes_consumed == 0)
			break;
		offset += decOp.u4_num_bytes_consumed;
	}
	return gotPicture;
}
