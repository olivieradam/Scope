/*
    Copyright (C) 2026, The AROS Development Team.
    All rights reserved.

    Toy Scope - Non-blocking Shared AHI & Datatypes Oscilloscope
*/

#define MUIMASTER_YES_INLINE_STDARG

#define DEBUG 0
#include <aros/debug.h>

#include <exec/types.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include <dos/dos.h>
#include <intuition/gadgetclass.h>
#include <intuition/icclass.h>
#include <intuition/classes.h>
#include <graphics/gfx.h>
#include <graphics/rastport.h>
#include <graphics/gfxmacros.h>
#include <utility/hooks.h>
#include <libraries/mui.h>
#include <libraries/asl.h>
#include <datatypes/datatypes.h>
#include <datatypes/datatypesclass.h>
#include <datatypes/soundclass.h>
#include <devices/ahi.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/muimaster.h>
#include <proto/asl.h>
#include <proto/datatypes.h>
#include <proto/ahi.h>
#include <clib/alib_protos.h>

#include "locale.h"

TEXT version[] = "$VER: Scope 1.11 (30.12.2026)";

struct Library *MUIMasterBase;
struct GfxBase *GfxBase;
struct IntuitionBase *IntuitionBase;
struct Library *AHIBase;
struct Library *AslBase;
struct Library *DataTypesBase;

static Object *app, *wnd, *scope_obj;
static Object *knob_gain, *txt_gain;
static Object *knob_time, *txt_time;
static Object *knob_trig, *txt_trig;
static Object *knob_ypos, *txt_ypos;
static Object *btn_hold, *btn_open, *txt_status;

#define CAPTURE_SAMPLES 4096
#define MAX_LIVE_VIS    2048
#define MIN_VISIBLE     128
#define DEFAULT_FREQ    44100

#define ID_GAIN_CHANGED 1
#define ID_TIME_CHANGED 2
#define ID_TRIG_CHANGED 3
#define ID_YPOS_CHANGED 4
#define ID_HOLD_TOGGLED 5
#define ID_WIN_ACTIVE   6
#define ID_WIN_INACTIVE 7
#define ID_OPEN_FILE    8

/* Ring buffer for lock-free transfer from AHI RecordHook to Main Task */
static WORD ring_buf[CAPTURE_SAMPLES * 2];
static volatile ULONG ring_write_pos = 0;

/* Active sample source buffer (points either to frozen_buf or loaded file buffer) */
static WORD frozen_buf[CAPTURE_SAMPLES];
static WORD *file_buf = NULL;
static ULONG file_samples_count = 0;
static ULONG current_sample_freq = DEFAULT_FREQ;
static char loaded_format_name[24] = "Sound";

static WORD *display_buf = NULL;
static ULONG display_buf_cap = 0;
static BOOL has_data = FALSE;

/* Scope parameters */
static IPTR gain_x10 = 10;           /* 10 = 1.0x ... 100 = 10.0x */
static IPTR visible_samples = 1024;  /* Displayed sample window */
static IPTR trigger_pct = 5;         /* Trigger threshold % (0 to 90%) */
static IPTR y_offset_pct = 0;        /* Vertical offset % (-50 to +50%) */
static IPTR is_held = FALSE;         /* Manual Hold/Pause toggle state */
static BOOL is_yielded = FALSE;      /* True when window is unfocused */
static BOOL is_ahi_busy = FALSE;     /* True if AHI could not be allocated */
static BOOL is_file_mode = FALSE;    /* True when displaying a loaded Datatype file */

/* AHI Device & Library handles */
static struct MsgPort *AHImp = NULL;
static struct AHIRequest *AHIio = NULL;
static BYTE AHI_dev_open = -1;
static struct AHIAudioCtrl *actrl = NULL;
static struct Task *main_task = NULL;
static LONG ahi_sigbit = -1;
static ULONG ahi_sig = 0;
static volatile ULONG samples_since_signal = 0;

/* =========================================================================
   AHI Record Hook (Runs in AHI audio task - DO NOT call MUI/Zune here!)
   ========================================================================= */

AROS_UFH3(IPTR, RecordHookFunc,
    AROS_UFHA(struct Hook *, hook, A0),
    AROS_UFHA(struct AHIAudioCtrl *, ctrl, A2),
    AROS_UFHA(struct AHIRecordMessage *, msg, A1))
{
    AROS_USERFUNC_INIT

    if (msg && msg->ahirm_Buffer && msg->ahirm_Length > 0 && !is_held && !is_file_mode)
    {
        const WORD *src = (const WORD *)msg->ahirm_Buffer;
        ULONG count = msg->ahirm_Length;
        ULONG wpos = ring_write_pos;

        for (ULONG i = 0; i < count; i++)
        {
            ring_buf[wpos] = src[i];
            wpos = (wpos + 1) % (CAPTURE_SAMPLES * 2);
        }
        ring_write_pos = wpos;
        samples_since_signal += count;

        if (samples_since_signal >= 2048 && main_task && ahi_sig)
        {
            samples_since_signal = 0;
            Signal(main_task, ahi_sig);
        }
    }

    return 0;
    AROS_USERFUNC_EXIT
}

static struct Hook RecordHook = {
    { NULL, NULL },
    (HOOKFUNC)RecordHookFunc,
    NULL,
    NULL
};

/* =========================================================================
   Custom MUI Scope Class with Graticule
   ========================================================================= */

#define MUIM_Scope_UpdateData (TAG_USER + 1)

struct MUIP_Scope_UpdateData
{
    STACKED ULONG MethodID;
    STACKED WORD *samples;
    STACKED ULONG count;
    STACKED LONG  trig_pct;
    STACKED LONG  ypos_pct;
};

struct ScopeData
{
    WORD *samples;
    ULONG count;
    LONG  trig_pct;
    LONG  ypos_pct;
};

static ULONG Scope_AskMinMax(struct IClass *cl, Object *obj, struct MUIP_AskMinMax *msg)
{
    DoSuperMethodA(cl, obj, (Msg)msg);

    msg->MinMaxInfo->MinWidth  += 200;
    msg->MinMaxInfo->MinHeight += 150;
    msg->MinMaxInfo->DefWidth  += 400;
    msg->MinMaxInfo->DefHeight += 280;
    msg->MinMaxInfo->MaxWidth  += MUI_MAXMAX;
    msg->MinMaxInfo->MaxHeight += MUI_MAXMAX;

    return 0;
}

static ULONG Scope_UpdateData(struct IClass *cl, Object *obj, struct MUIP_Scope_UpdateData *msg)
{
    struct ScopeData *data = INST_DATA(cl, obj);
    data->samples  = msg->samples;
    data->count    = msg->count;
    data->trig_pct = msg->trig_pct;
    data->ypos_pct = msg->ypos_pct;

    MUI_Redraw(obj, MADF_DRAWUPDATE);
    return 0;
}

static ULONG Scope_Draw(struct IClass *cl, Object *obj, struct MUIP_Draw *msg)
{
    struct ScopeData *data = INST_DATA(cl, obj);

    DoSuperMethodA(cl, obj, (Msg)msg);

    if (msg->flags & (MADF_DRAWOBJECT | MADF_DRAWUPDATE))
    {
        struct RastPort *rp = _rp(obj);
        WORD left   = _mleft(obj);
        WORD top    = _mtop(obj);
        WORD width  = _mwidth(obj);
        WORD height = _mheight(obj);
        WORD right  = left + width - 1;
        WORD bottom = top + height - 1;
        WORD mid_y  = top + (height / 2);

        if (width <= 4 || height <= 4)
            return 0;

        /* 1. Background */
        SetAPen(rp, _pens(obj)[MPEN_SHADOW]);
        RectFill(rp, left, top, right, bottom);

        /* 2. Graticule (10x8 divisions) */
        SetAPen(rp, _pens(obj)[MPEN_HALFSHADOW]);

        for (int col = 1; col < 10; col++)
        {
            WORD x = left + (col * width) / 10;
            SetDrPt(rp, (col == 5) ? 0xFFFF : 0x5555);
            Move(rp, x, top);
            Draw(rp, x, bottom);
        }

        for (int row = 1; row < 8; row++)
        {
            WORD y = top + (row * height) / 8;
            SetDrPt(rp, (row == 4) ? 0xFFFF : 0x5555);
            Move(rp, left, y);
            Draw(rp, right, y);
        }

        /* Offset 0V reference line */
        WORD base_y = mid_y - (WORD)((data->ypos_pct * (height / 2)) / 100);
        if (data->ypos_pct != 0 && base_y >= top && base_y <= bottom)
        {
            SetAPen(rp, _pens(obj)[MPEN_HALFSHINE]);
            SetDrPt(rp, 0xAAAA);
            Move(rp, left, base_y);
            Draw(rp, right, base_y);
        }

        /* 3. Trigger threshold line */
        if (data->trig_pct > 0)
        {
            WORD trig_y = base_y - (WORD)((data->trig_pct * (height / 2)) / 100);
            if (trig_y >= top && trig_y <= bottom)
            {
                SetAPen(rp, _pens(obj)[MPEN_FILL]);
                SetDrPt(rp, 0x3333);
                Move(rp, left, trig_y);
                Draw(rp, right, trig_y);
            }
        }

        SetDrPt(rp, 0xFFFF);

        /* 4. Waveform trace */
        if (data->samples && data->count > 1)
        {
            SetAPen(rp, _pens(obj)[MPEN_SHINE]);

            LONG half_h = (height / 2) - 2;
            ULONG count = data->count;

            for (WORD px = 0; px < width; px++)
            {
                ULONG idx = ((ULONG)px * (count - 1)) / (ULONG)(width - 1);
                LONG sample = data->samples[idx];
                WORD py = base_y - (WORD)((sample * half_h) / 32768L);

                if (py < top) py = top;
                if (py > bottom) py = bottom;

                if (px == 0)
                    Move(rp, left + px, py);
                else
                    Draw(rp, left + px, py);
            }
        }
    }

    return 0;
}

BOOPSI_DISPATCHER(IPTR, Scope_Dispatcher, cl, obj, msg)
{
    switch (msg->MethodID)
    {
        case MUIM_AskMinMax:         return Scope_AskMinMax(cl, obj, (struct MUIP_AskMinMax *)msg);
        case MUIM_Draw:              return Scope_Draw(cl, obj, (struct MUIP_Draw *)msg);
        case MUIM_Scope_UpdateData:  return Scope_UpdateData(cl, obj, (struct MUIP_Scope_UpdateData *)msg);
        default:                     return DoSuperMethodA(cl, obj, msg);
    }
}
BOOPSI_DISPATCHER_END

/* =========================================================================
   Shared AHI Library Initialization & Cleanup
   ========================================================================= */

BOOL StartAudioCapture(void)
{
    if (actrl)
    {
        is_ahi_busy = FALSE;
        return TRUE;
    }

    actrl = AHI_AllocAudio(
        AHIA_AudioID,    AHI_DEFAULT_ID,
        AHIA_MixFreq,    DEFAULT_FREQ,
        AHIA_Channels,   1,
        AHIA_Sounds,     1,
        AHIA_RecordFunc, (IPTR)&RecordHook,
        TAG_DONE);

    if (!actrl)
    {
        is_ahi_busy = TRUE;
        return FALSE;
    }

    if (AHI_ControlAudio(actrl, AHIC_Record, TRUE, TAG_DONE) != AHIE_OK)
    {
        AHI_FreeAudio(actrl);
        actrl = NULL;
        is_ahi_busy = TRUE;
        return FALSE;
    }

    is_ahi_busy = FALSE;
    return TRUE;
}

void StopAudioCapture(void)
{
    if (actrl)
    {
        AHI_ControlAudio(actrl, AHIC_Record, FALSE, TAG_DONE);
        AHI_FreeAudio(actrl);
        actrl = NULL;
    }
}

BOOL InitAHI(void)
{
    AHImp = CreateMsgPort();
    if (!AHImp) return FALSE;

    AHIio = (struct AHIRequest *)CreateIORequest(AHImp, sizeof(struct AHIRequest));
    if (!AHIio) return FALSE;

    AHIio->ahir_Version = 4;
    AHI_dev_open = OpenDevice(AHINAME, AHI_NO_UNIT, (struct IORequest *)AHIio, 0);
    if (AHI_dev_open != 0)
        return FALSE;

    AHIBase = (struct Library *)AHIio->ahir_Std.io_Device;

    main_task = FindTask(NULL);
    ahi_sigbit = AllocSignal(-1);
    if (ahi_sigbit == -1) return FALSE;
    ahi_sig = 1L << ahi_sigbit;

    return StartAudioCapture();
}

void CleanupAHI(void)
{
    StopAudioCapture();

    if (ahi_sigbit != -1)
    {
        FreeSignal(ahi_sigbit);
        ahi_sigbit = -1;
    }
    if (AHI_dev_open == 0)
    {
        CloseDevice((struct IORequest *)AHIio);
        AHI_dev_open = -1;
    }
    if (AHIio)
    {
        DeleteIORequest((struct IORequest *)AHIio);
        AHIio = NULL;
    }
    if (AHImp)
    {
        DeleteMsgPort(AHImp);
        AHImp = NULL;
    }
    AHIBase = NULL;
}

/* =========================================================================
   Datatypes Audio File Loader (8SVX, WAV, etc.)
   ========================================================================= */

BOOL EnsureDisplayBuffer(ULONG needed)
{
    if (display_buf && display_buf_cap >= needed)
        return TRUE;

    WORD *new_buf = (WORD *)realloc(display_buf, needed * sizeof(WORD));
    if (!new_buf)
        return FALSE;

    display_buf = new_buf;
    display_buf_cap = needed;
    return TRUE;
}

void FreeLoadedFile(void)
{
    if (file_buf)
    {
        free(file_buf);
        file_buf = NULL;
    }
    file_samples_count = 0;
    is_file_mode = FALSE;
}

BOOL LoadSoundDatatypeFile(const char *filepath)
{
    Object *dto;
    BYTE *sample_ptr = NULL;
    ULONG sample_len = 0;
    ULONG sample_freq = DEFAULT_FREQ;
    struct DataType *dtn = NULL;

    if (!DataTypesBase)
        return FALSE;

    dto = NewDTObject((APTR)filepath,
        DTA_SourceType, DTST_FILE,
        DTA_GroupID,    GID_SOUND,
        TAG_DONE);

    if (!dto)
        return FALSE;

    GetDTAttrs(dto,
        DTA_DataType,      (IPTR)&dtn,
        SDTA_Sample,       (IPTR)&sample_ptr,
        SDTA_SampleLength, (IPTR)&sample_len,
        SDTA_SamplesPerSec,(IPTR)&sample_freq,
        TAG_DONE);

    if (!sample_ptr || sample_len == 0)
    {
        DisposeDTObject(dto);
        return FALSE;
    }

    WORD *new_samples = (WORD *)malloc(sample_len * sizeof(WORD));
    if (!new_samples)
    {
        DisposeDTObject(dto);
        return FALSE;
    }

    /* Convert 8-bit signed Datatype PCM (8SVX / WAV 8-bit) to 16-bit WORD */
    for (ULONG i = 0; i < sample_len; i++)
    {
        new_samples[i] = (WORD)((WORD)sample_ptr[i] << 8);
    }

    /* Extract datatype format name (e.g. "8SVX", "WAV") */
    if (dtn && dtn->dtn_Header && dtn->dtn_Header->dth_Name)
    {
        snprintf(loaded_format_name, sizeof(loaded_format_name), "%s", dtn->dtn_Header->dth_Name);
    }
    else
    {
        snprintf(loaded_format_name, sizeof(loaded_format_name), "Sound");
    }

    DisposeDTObject(dto);

    FreeLoadedFile();
    file_buf = new_samples;
    file_samples_count = sample_len;
    current_sample_freq = (sample_freq > 0) ? sample_freq : DEFAULT_FREQ;
    is_file_mode = TRUE;
    has_data = TRUE;

    /* Adjust timebase knob bounds to match loaded sample length */
    ULONG max_vis = (file_samples_count > MIN_VISIBLE) ? file_samples_count : MIN_VISIBLE;
    if (max_vis > 65536UL) max_vis = 65536UL;

    if ((ULONG)visible_samples > max_vis)
        visible_samples = max_vis;

    SetAttrs(knob_time,
        MUIA_Numeric_Max,   (IPTR)max_vis,
        MUIA_Numeric_Value, (IPTR)visible_samples,
        TAG_DONE);

    return TRUE;
}

void OpenFileWithASL(void)
{
    struct FileRequester *freq;

    if (!AslBase)
        return;

    /* Pause AHI capture while ASL file requester is open */
    StopAudioCapture();

    freq = (struct FileRequester *)MUI_AllocAslRequestTags(ASL_FileRequest,
        ASLFR_TitleText,     (IPTR)"Select Audio File (8SVX / WAV)",
        ASLFR_DoPatterns,    TRUE,
        ASLFR_InitialPattern,(IPTR)"#?.(8svx|wav|iff|svx|snd)",
        TAG_DONE);

    if (freq)
    {
        if (MUI_AslRequestTags(freq, TAG_DONE))
        {
            char fullpath[512];
            strncpy(fullpath, freq->fr_Drawer, sizeof(fullpath) - 1);
            fullpath[sizeof(fullpath) - 1] = '\0';

            if (AddPart(fullpath, freq->fr_File, sizeof(fullpath)))
            {
                if (LoadSoundDatatypeFile(fullpath))
                {
                    /* Engage Hold button to indicate static file inspection */
                    set(btn_hold, MUIA_Selected, TRUE);
                    is_held = TRUE;
                }
            }
        }
        MUI_FreeAslRequest(freq);
    }

    /* If no file was loaded and not paused, resume live AHI capture */
    if (!is_file_mode && !is_held && !is_yielded)
    {
        StartAudioCapture();
    }
}

/* =========================================================================
   Waveform Processing & UI Updates
   ========================================================================= */

void CopyLatestFromRing(WORD *dst, ULONG count)
{
    ULONG total = CAPTURE_SAMPLES * 2;
    ULONG wpos = ring_write_pos;
    ULONG start = (wpos + total - count) % total;

    for (ULONG i = 0; i < count; i++)
    {
        dst[i] = ring_buf[(start + i) % total];
    }
}

void ProcessWaveform(const WORD *src, ULONG src_total, WORD *dst, ULONG vis_count)
{
    ULONG start_idx = 0;

    if (vis_count > src_total)
        vis_count = src_total;

    ULONG max_search = src_total - vis_count;

    LONG threshold = ((LONG)trigger_pct * 32767L) / 100L;
    if (gain_x10 > 0)
        threshold = (threshold * 10L) / (LONG)gain_x10;

    if (trigger_pct > 0 && max_search > 1)
    {
        for (ULONG i = 1; i < max_search; i++)
        {
            if (src[i - 1] < threshold && src[i] >= threshold)
            {
                start_idx = i;
                break;
            }
        }
    }

    for (ULONG i = 0; i < vis_count; i++)
    {
        LONG val = ((LONG)src[start_idx + i] * (LONG)gain_x10) / 10L;
        if (val > 32767) val = 32767;
        else if (val < -32768) val = -32768;
        dst[i] = (WORD)val;
    }
}

void RefreshScopeDisplay(void)
{
    const WORD *src_ptr;
    ULONG src_len;
    ULONG vis;

    if (!has_data || !scope_obj)
        return;

    if (is_file_mode && file_buf && file_samples_count > 0)
    {
        src_ptr = file_buf;
        src_len = file_samples_count;
    }
    else
    {
        src_ptr = frozen_buf;
        src_len = CAPTURE_SAMPLES;
    }

    vis = (ULONG)visible_samples;
    if (vis > src_len)
        vis = src_len;

    if (!EnsureDisplayBuffer(vis))
        return;

    ProcessWaveform(src_ptr, src_len, display_buf, vis);
    DoMethod(scope_obj, MUIM_Scope_UpdateData,
        (IPTR)display_buf, vis, (LONG)trigger_pct, (LONG)y_offset_pct);
}

void UpdateStatusLabel(void)
{
    static char status_buf[64];
    char fmt_buf[64];

    if (last_error_msg[0] != '\0')
    {
        snprintf(fmt_buf, sizeof(fmt_buf), "\033c%s", (const char *)_(MSG_STATE_ERR));
        snprintf(status_buf, sizeof(status_buf), fmt_buf, last_error_msg);
    }
    else if (is_file_mode)
    {
        snprintf(fmt_buf, sizeof(fmt_buf), "\033c%s", (const char *)_(MSG_STATE_MODE));
        snprintf(status_buf, sizeof(status_buf), fmt_buf, loaded_format_name);
    }
    else if (is_held)
    {
        snprintf(status_buf, sizeof(status_buf), "\033c%s", (const char *)_(MSG_STATE_PAUSED));
    }
    else if (is_yielded)
    {
        snprintf(status_buf, sizeof(status_buf), "\033c%s", (const char *)_(MSG_STATE_YIELDED));
    }
    else if (is_ahi_busy || !actrl)
    {
        snprintf(status_buf, sizeof(status_buf), "\033c%s", (const char *)_(MSG_STATE_BUSY));
    }
    else
    {
        snprintf(status_buf, sizeof(status_buf), "\033c%s", (const char *)_(MSG_STATE_LIVE));
    }

    if (txt_status)
        set(txt_status, MUIA_Text_Contents, (IPTR)status_buf);
}

void UpdateLabels(void)
{
    char buf[48];
    ULONG freq = (current_sample_freq > 0) ? current_sample_freq : DEFAULT_FREQ;
    ULONG ms_x10 = ((ULONG)visible_samples * 10000UL) / freq;

    snprintf(buf, sizeof(buf), (const char *)_(MSG_LBL_GAIN),
        (long)(gain_x10 / 10), (long)(gain_x10 % 10));
    set(txt_gain, MUIA_Text_Contents, (IPTR)buf);

    snprintf(buf, sizeof(buf), (const char *)_(MSG_LBL_TIMEBASE),
        (unsigned long)(ms_x10 / 10), (unsigned long)(ms_x10 % 10));
    set(txt_time, MUIA_Text_Contents, (IPTR)buf);

    if (trigger_pct == 0)
        snprintf(buf, sizeof(buf), "%s", (const char *)_(MSG_LBL_TRIG_OFF));
    else
        snprintf(buf, sizeof(buf), (const char *)_(MSG_LBL_TRIG_VAL), (long)trigger_pct);
    set(txt_trig, MUIA_Text_Contents, (IPTR)buf);

    snprintf(buf, sizeof(buf), (const char *)_(MSG_LBL_YPOS), (long)y_offset_pct);
    set(txt_ypos, MUIA_Text_Contents, (IPTR)buf);
}

/* =========================================================================
   Main Program
   ========================================================================= */

int main(void)
{
    struct MUI_CustomClass *mcc_scope = NULL;
    Locale_Initialize();

    MUIMasterBase = (struct Library *)OpenLibrary("muimaster.library", 0);
    GfxBase       = (struct GfxBase *)OpenLibrary("graphics.library", 0);
    IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 0);
    AslBase       = OpenLibrary("asl.library", 0);
    DataTypesBase = OpenLibrary("datatypes.library", 0);

    if (!MUIMasterBase || !GfxBase || !IntuitionBase)
        goto cleanup_libs;

    EnsureDisplayBuffer(MAX_LIVE_VIS);

    mcc_scope = MUI_CreateCustomClass(NULL, MUIC_Area, NULL, sizeof(struct ScopeData), Scope_Dispatcher);
    if (!mcc_scope)
        goto cleanup_libs;

    scope_obj = NewObject(mcc_scope->mcc_Class, NULL,
        MUIA_Frame, MUIV_Frame_Group,
        TAG_DONE);

    app = (Object *)ApplicationObject,
        MUIA_Application_Title, (IPTR) "Scope",
        MUIA_Application_Version, (IPTR) version,
        MUIA_Application_Copyright, (IPTR) "2026 The AROS Dev Team",
        MUIA_Application_Author, (IPTR) "Adam",
        MUIA_Application_Description, (IPTR) _(MSG_APP_DESCRIPTION),
        MUIA_Application_Base, (IPTR) "SCOPE",
        MUIA_Window_Activate, TRUE,
        SubWindow, (IPTR)(wnd = WindowObject,
            MUIA_Window_Title, (IPTR) "Scope",
            MUIA_Window_ID, MAKE_ID('S', 'C', 'O', 'P'),
            WindowContents, (IPTR)(HGroup,
                /* Oscilloscope Display Frame */
                Child, (IPTR)(VGroup,
                    GroupFrame,
                    Child, (IPTR)scope_obj,
                End),

                /* Right Sidebar: Settings + Controls */
                Child, (IPTR)(VGroup,
                    MUIA_Weight, 0,
                    /* Group 1: Settings (2x2 Knobs) */
                    Child, (IPTR)(VGroup,
                        GroupFrameT((IPTR)_(MSG_GRP_SETTINGS)),
                        Child, (IPTR)VSpace(0),
                        Child, (IPTR)(ColGroup(2),
                            Child, (IPTR)(VGroup,
                                Child, (IPTR)(knob_gain = KnobObject,
                                    MUIA_Numeric_Min, 10,
                                    MUIA_Numeric_Max, 100,
                                    MUIA_Numeric_Value, gain_x10,
                                End),
                                Child, (IPTR)(txt_gain = TextObject,
                                    MUIA_Text_PreParse, (IPTR)"\033c",
                                    MUIA_Text_Contents, (IPTR)"Gain: 1.0x",
                                End),
                            End),
                            Child, (IPTR)(VGroup,
                                Child, (IPTR)(knob_time = KnobObject,
                                    MUIA_Numeric_Min, MIN_VISIBLE,
                                    MUIA_Numeric_Max, MAX_LIVE_VIS,
                                    MUIA_Numeric_Value, visible_samples,
                                End),
                                Child, (IPTR)(txt_time = TextObject,
                                    MUIA_Text_PreParse, (IPTR)"\033c",
                                    MUIA_Text_Contents, (IPTR)"Base: 23.2 ms",
                                End),
                            End),
                            Child, (IPTR)(VGroup,
                                Child, (IPTR)(knob_trig = KnobObject,
                                    MUIA_Numeric_Min, 0,
                                    MUIA_Numeric_Max, 90,
                                    MUIA_Numeric_Value, trigger_pct,
                                End),
                                Child, (IPTR)(txt_trig = TextObject,
                                    MUIA_Text_PreParse, (IPTR)"\033c",
                                    MUIA_Text_Contents, (IPTR)"Trig: +5%",
                                End),
                            End),
                            Child, (IPTR)(VGroup,
                                Child, (IPTR)(knob_ypos = KnobObject,
                                    MUIA_Numeric_Min, -50,
                                    MUIA_Numeric_Max, 50,
                                    MUIA_Numeric_Value, y_offset_pct,
                                End),
                                Child, (IPTR)(txt_ypos = TextObject,
                                    MUIA_Text_PreParse, (IPTR)"\033c",
                                    MUIA_Text_Contents, (IPTR)"Pos Y: +0%",
                                End),
                            End),
                        End),
                        Child, (IPTR)VSpace(0),
                    End),
                    /* Group 2: Controles (Pause, Load File, Status) */
                    Child, (IPTR)(VGroup,
                        MUIA_Weight, 0,
                        GroupFrameT((IPTR)"Controles"),
                        Child, (IPTR)(btn_hold = TextObject,
                            ButtonFrame,
                            MUIA_Background, MUII_ButtonBack,
                            MUIA_InputMode, MUIV_InputMode_Toggle,
                            MUIA_Text_PreParse, (IPTR)"\033c",
                            MUIA_Text_Contents, (IPTR)"Hold / Pause",
                        End),
                        Child, (IPTR)(btn_open = SimpleButton((IPTR)"Open File...")),
                        Child, (IPTR)(txt_status = TextObject,
                            TextFrame,
                            MUIA_Background, MUII_TextBack,
                            MUIA_Text_Contents, (IPTR)"\033cState: Live",
                        End),
                    End),
                End),
            End),
        End),
    End;

    if (app)
    {
        if (InitAHI())
        {
            ULONG sigs = 0;
            ULONG ret_id;

            DoMethod(wnd, MUIM_Notify, MUIA_Window_CloseRequest, TRUE, (IPTR)app,
                2, MUIM_Application_ReturnID, MUIV_Application_ReturnID_Quit);

            DoMethod(wnd, MUIM_Notify, MUIA_Window_Activate, TRUE, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_WIN_ACTIVE);

            DoMethod(wnd, MUIM_Notify, MUIA_Window_Activate, FALSE, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_WIN_INACTIVE);

            DoMethod(knob_gain, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_GAIN_CHANGED);

            DoMethod(knob_time, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_TIME_CHANGED);

            DoMethod(knob_trig, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_TRIG_CHANGED);

            DoMethod(knob_ypos, MUIM_Notify, MUIA_Numeric_Value, MUIV_EveryTime, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_YPOS_CHANGED);

            DoMethod(btn_hold, MUIM_Notify, MUIA_Selected, MUIV_EveryTime, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_HOLD_TOGGLED);

            DoMethod(btn_open, MUIM_Notify, MUIA_Pressed, FALSE, (IPTR)app,
                2, MUIM_Application_ReturnID, ID_OPEN_FILE);

            UpdateLabels();
            UpdateStatusLabel();
            set(wnd, MUIA_Window_Open, TRUE);

            while ((ret_id = DoMethod(app, MUIM_Application_NewInput, (IPTR)&sigs)) != MUIV_Application_ReturnID_Quit)
            {
                if (ret_id == ID_GAIN_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_gain, &gain_x10);
                    UpdateLabels();
                    if (is_held || is_yielded || is_ahi_busy || is_file_mode) RefreshScopeDisplay();
                }
                else if (ret_id == ID_TIME_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_time, &visible_samples);
                    UpdateLabels();
                    if (is_held || is_yielded || is_ahi_busy || is_file_mode) RefreshScopeDisplay();
                }
                else if (ret_id == ID_TRIG_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_trig, &trigger_pct);
                    UpdateLabels();
                    if (is_held || is_yielded || is_ahi_busy || is_file_mode) RefreshScopeDisplay();
                }
                else if (ret_id == ID_YPOS_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_ypos, &y_offset_pct);
                    UpdateLabels();
                    if (is_held || is_yielded || is_ahi_busy || is_file_mode) RefreshScopeDisplay();
                }
                else if (ret_id == ID_HOLD_TOGGLED)
                {
                    GetAttr(MUIA_Selected, btn_hold, &is_held);
                    if (is_held)
                    {
                        StopAudioCapture();
                        RefreshScopeDisplay();
                    }
                    else
                    {
                        /* Unpausing exits static file mode and returns to live AHI */
                        if (is_file_mode)
                        {
                            FreeLoadedFile();
                            current_sample_freq = DEFAULT_FREQ;
                            if ((ULONG)visible_samples > MAX_LIVE_VIS)
                                visible_samples = MAX_LIVE_VIS;
                            SetAttrs(knob_time,
                                MUIA_Numeric_Max,   (IPTR)MAX_LIVE_VIS,
                                MUIA_Numeric_Value, (IPTR)visible_samples,
                                TAG_DONE);
                            UpdateLabels();
                        }

                        if (!is_yielded)
                        {
                            if (!StartAudioCapture())
                            {
                                set(btn_hold, MUIA_Selected, TRUE);
                                is_held = TRUE;
                            }
                        }
                    }
                    UpdateStatusLabel();
                }
                else if (ret_id == ID_OPEN_FILE)
                {
                    OpenFileWithASL();
                    UpdateLabels();
                    UpdateStatusLabel();
                    RefreshScopeDisplay();
                }
                else if (ret_id == ID_WIN_INACTIVE)
                {
                    is_yielded = TRUE;
                    StopAudioCapture();
                    UpdateStatusLabel();
                }
                else if (ret_id == ID_WIN_ACTIVE)
                {
                    is_yielded = FALSE;
                    if (!is_held && !is_file_mode)
                    {
                        if (!StartAudioCapture())
                        {
                            set(btn_hold, MUIA_Selected, TRUE);
                            is_held = TRUE;
                        }
                    }
                    UpdateStatusLabel();
                }

                ULONG received = Wait(sigs | ahi_sig | SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D);

                if (received & (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D))
                    break;

                if (received & ahi_sig)
                {
                    if (!is_held && !is_yielded && !is_file_mode)
                    {
                        CopyLatestFromRing(frozen_buf, CAPTURE_SAMPLES);
                        has_data = TRUE;
                        RefreshScopeDisplay();
                    }
                }

                sigs = received & ~ahi_sig;
            }

            set(wnd, MUIA_Window_Open, FALSE);
            CleanupAHI();
        }
        MUI_DisposeObject(app);
    }

    FreeLoadedFile();
    if (display_buf)
        free(display_buf);

    if (mcc_scope)
        MUI_DeleteCustomClass(mcc_scope);

cleanup_libs:
    if (DataTypesBase) CloseLibrary(DataTypesBase);
    if (AslBase) CloseLibrary(AslBase);
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (MUIMasterBase) CloseLibrary(MUIMasterBase);
    return 0;
}
