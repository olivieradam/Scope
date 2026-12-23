/*
    Copyright (C) 2026, The AROS Development Team.
    All rights reserved.

    Toy Scope - Real-time AHI Oscilloscope (Gain, Timebase, Trigger, Y-Offset, Hold)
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
#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/muimaster.h>
#include <clib/alib_protos.h>

#include <libraries/mui.h>
#include <devices/ahi.h>

TEXT version[] = "$VER: Scope 1.06 (23.12.2026)";

struct Library *MUIMasterBase;
struct GfxBase *GfxBase;
struct IntuitionBase *IntuitionBase;

static Object *app, *wnd, *scope_obj;
static Object *knob_gain, *txt_gain;
static Object *knob_time, *txt_time;
static Object *knob_trig, *txt_trig;
static Object *knob_ypos, *txt_ypos;
static Object *btn_hold;

#define CAPTURE_SAMPLES 4096
#define MAX_VISIBLE     2048
#define MIN_VISIBLE     128
#define SAMPLE_FREQ     44100

#define ID_GAIN_CHANGED 1
#define ID_TIME_CHANGED 2
#define ID_TRIG_CHANGED 3
#define ID_YPOS_CHANGED 4
#define ID_HOLD_TOGGLED 5

/* Buffers audio */
static WORD audio_buf[2][CAPTURE_SAMPLES];
static WORD frozen_buf[CAPTURE_SAMPLES];
static WORD display_buf[MAX_VISIBLE];
static int active_buf = 0;
static BOOL has_frozen_data = FALSE;

/* Parametres de l'oscilloscope */
static IPTR gain_x10 = 10;           /* 10 = 1.0x ... 100 = 10.0x */
static IPTR visible_samples = 1024;  /* Fenetre temporelle affichee */
static IPTR trigger_pct = 5;         /* Seuil en % (0 a 90%) */
static IPTR y_offset_pct = 0;        /* Decalage vertical en % (-50 a +50%) */
static IPTR is_held = FALSE;         /* Etat du bouton Hold */

static struct MsgPort *AHImp = NULL;
static struct AHIRequest *AHIio = NULL;
static BYTE AHI_open = -1;

/* =========================================================================
   Classe MUI personnalisee pour l'ecran d'oscilloscope avec grille graduee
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
    msg->MinMaxInfo->DefHeight += 260;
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

        /* 1. Effacer l'interieur avec la couleur de fond sombre (SHADOWPEN) */
        SetAPen(rp, _pens(obj)[MPEN_SHADOW]);
        RectFill(rp, left, top, right, bottom);

        /* 2. Dessiner la grille graduee (10 colonnes x 8 lignes) */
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

        /* Ligne de reference 0V decalee (si ypos_pct != 0) */
        WORD base_y = mid_y - (WORD)((data->ypos_pct * (height / 2)) / 100);
        if (data->ypos_pct != 0 && base_y >= top && base_y <= bottom)
        {
            SetAPen(rp, _pens(obj)[MPEN_HALFSHINE]);
            SetDrPt(rp, 0xAAAA);
            Move(rp, left, base_y);
            Draw(rp, right, base_y);
        }

        /* 3. Ligne repere du niveau de Trigger (si actif) */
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

        /* 4. Tracer la forme d'onde avec decalage vertical */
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
   Gestion Audio AHI
   ========================================================================= */

BOOL InitAHI(void)
{
    AHImp = CreateMsgPort();
    if (!AHImp) return FALSE;

    AHIio = (struct AHIRequest *)CreateIORequest(AHImp, sizeof(struct AHIRequest));
    if (!AHIio) return FALSE;

    AHIio->ahir_Version = 4;
    AHI_open = OpenDevice(AHINAME, AHI_DEFAULT_UNIT, (struct IORequest *)AHIio, 0);
    if (AHI_open != 0) return FALSE;

    return TRUE;
}

void StartAsyncRecord(int buf_idx)
{
    AHIio->ahir_Std.io_Message.mn_Node.ln_Pri = 0;
    AHIio->ahir_Std.io_Command = CMD_READ;
    AHIio->ahir_Std.io_Data    = audio_buf[buf_idx];
    AHIio->ahir_Std.io_Length  = CAPTURE_SAMPLES * sizeof(WORD);
    AHIio->ahir_Std.io_Offset  = 0;
    AHIio->ahir_Type           = AHIST_M16S;
    AHIio->ahir_Frequency      = SAMPLE_FREQ;

    SendIO((struct IORequest *)AHIio);
}

void CleanupAHI(void)
{
    if (AHI_open == 0)
    {
        if (!CheckIO((struct IORequest *)AHIio))
        {
            AbortIO((struct IORequest *)AHIio);
            WaitIO((struct IORequest *)AHIio);
        }
        CloseDevice((struct IORequest *)AHIio);
    }
    if (AHIio) DeleteIORequest((struct IORequest *)AHIio);
    if (AHImp) DeleteMsgPort(AHImp);
}

void ProcessWaveform(const WORD *src, WORD *dst, ULONG vis_count)
{
    ULONG start_idx = 0;
    ULONG max_search = CAPTURE_SAMPLES - vis_count;

    LONG threshold = ((LONG)trigger_pct * 32767L) / 100L;
    if (gain_x10 > 0)
        threshold = (threshold * 10L) / (LONG)gain_x10;

    if (trigger_pct > 0)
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
    if (!has_frozen_data || !scope_obj)
        return;

    ProcessWaveform(frozen_buf, display_buf, (ULONG)visible_samples);
    DoMethod(scope_obj, MUIM_Scope_UpdateData,
        (IPTR)display_buf, (ULONG)visible_samples, (LONG)trigger_pct, (LONG)y_offset_pct);
}

void UpdateLabels(void)
{
    char buf[48];
    ULONG ms_x10 = ((ULONG)visible_samples * 10000UL) / SAMPLE_FREQ;

    snprintf(buf, sizeof(buf), "Gain: %ld.%ldx", (long)(gain_x10 / 10), (long)(gain_x10 % 10));
    set(txt_gain, MUIA_Text_Contents, (IPTR)buf);

    snprintf(buf, sizeof(buf), "Base: %lu.%lu ms", (unsigned long)(ms_x10 / 10), (unsigned long)(ms_x10 % 10));
    set(txt_time, MUIA_Text_Contents, (IPTR)buf);

    if (trigger_pct == 0)
        snprintf(buf, sizeof(buf), "Trig: Off");
    else
        snprintf(buf, sizeof(buf), "Trig: +%ld%%", (long)trigger_pct);
    set(txt_trig, MUIA_Text_Contents, (IPTR)buf);

    snprintf(buf, sizeof(buf), "Pos Y: %+ld%%", (long)y_offset_pct);
    set(txt_ypos, MUIA_Text_Contents, (IPTR)buf);
}

/* =========================================================================
   Programme Principal
   ========================================================================= */

int main(void)
{
    struct MUI_CustomClass *mcc_scope = NULL;

    MUIMasterBase = (struct Library *)OpenLibrary("muimaster.library", 0);
    GfxBase       = (struct GfxBase *)OpenLibrary("graphics.library", 0);
    IntuitionBase = (struct IntuitionBase *)OpenLibrary("intuition.library", 0);

    if (!MUIMasterBase || !GfxBase || !IntuitionBase)
        goto cleanup_libs;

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
        MUIA_Application_Description, (IPTR) "A Scope Toy",
        MUIA_Application_Base, (IPTR) "SCOPE",
        MUIA_Window_Activate, TRUE,
        SubWindow, (IPTR)(wnd = WindowObject,
            MUIA_Window_Title, (IPTR) "Scope",
            MUIA_Window_ID, MAKE_ID('S', 'C', 'O', 'P'),
            WindowContents, (IPTR)(HGroup,
                /* Groupe conteneur avec bordure simple configurable Zune */
                Child, (IPTR)(VGroup,
                    GroupFrame,
                    Child, (IPTR)scope_obj,
                End),
                /* Panneau de reglages : Grille 2x2 de Knobs (2 de haut) + Bouton Hold */
                Child, (IPTR)(VGroup,
                    MUIA_Weight, 0,
                    GroupFrameT((IPTR)"Reglages"),
                    Child, (IPTR)VSpace(0),
                    Child, (IPTR)(ColGroup(2),
                        /* Colonne 1, Ligne 1 : Gain */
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
                        /* Colonne 2, Ligne 1 : Base de temps */
                        Child, (IPTR)(VGroup,
                            Child, (IPTR)(knob_time = KnobObject,
                                MUIA_Numeric_Min, MIN_VISIBLE,
                                MUIA_Numeric_Max, MAX_VISIBLE,
                                MUIA_Numeric_Value, visible_samples,
                            End),
                            Child, (IPTR)(txt_time = TextObject,
                                MUIA_Text_PreParse, (IPTR)"\033c",
                                MUIA_Text_Contents, (IPTR)"Base: 23.2 ms",
                            End),
                        End),
                        /* Colonne 1, Ligne 2 : Trigger */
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
                        /* Colonne 2, Ligne 2 : Decalage vertical (Pos Y) */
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
                    Child, (IPTR)VSpace(8),
                    /* Bouton a bascule Pause / Hold */
                    Child, (IPTR)(btn_hold = TextObject,
                        ButtonFrame,
                        MUIA_Background, MUII_ButtonBack,
                        MUIA_InputMode, MUIV_InputMode_Toggle,
                        MUIA_Text_PreParse, (IPTR)"\033c",
                        MUIA_Text_Contents, (IPTR)"Hold / Pause",
                    End),
                    Child, (IPTR)VSpace(0),
                End),
            End),
        End),
    End;

    if (app)
    {
        if (InitAHI())
        {
            ULONG sigs = 0;
            ULONG ahi_sig = 1L << AHImp->mp_SigBit;
            ULONG ret_id;

            DoMethod(wnd, MUIM_Notify, MUIA_Window_CloseRequest, TRUE, (IPTR)app,
                2, MUIM_Application_ReturnID, MUIV_Application_ReturnID_Quit);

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

            UpdateLabels();
            set(wnd, MUIA_Window_Open, TRUE);

            StartAsyncRecord(active_buf);

            while ((ret_id = DoMethod(app, MUIM_Application_NewInput, (IPTR)&sigs)) != MUIV_Application_ReturnID_Quit)
            {
                if (ret_id == ID_GAIN_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_gain, &gain_x10);
                    UpdateLabels();
                    if (is_held) RefreshScopeDisplay();
                }
                else if (ret_id == ID_TIME_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_time, &visible_samples);
                    UpdateLabels();
                    if (is_held) RefreshScopeDisplay();
                }
                else if (ret_id == ID_TRIG_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_trig, &trigger_pct);
                    UpdateLabels();
                    if (is_held) RefreshScopeDisplay();
                }
                else if (ret_id == ID_YPOS_CHANGED)
                {
                    GetAttr(MUIA_Numeric_Value, knob_ypos, &y_offset_pct);
                    UpdateLabels();
                    if (is_held) RefreshScopeDisplay();
                }
                else if (ret_id == ID_HOLD_TOGGLED)
                {
                    GetAttr(MUIA_Selected, btn_hold, &is_held);
                    if (is_held) RefreshScopeDisplay();
                }

                ULONG received = Wait(sigs | ahi_sig | SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D);

                if (received & (SIGBREAKF_CTRL_C | SIGBREAKF_CTRL_D))
                    break;

                if (received & ahi_sig)
                {
                    struct AHIRequest *req;
                    while ((req = (struct AHIRequest *)GetMsg(AHImp)))
                    {
                        if (req->ahir_Std.io_Error == 0)
                        {
                            int ready_buf = active_buf;

                            active_buf ^= 1;
                            StartAsyncRecord(active_buf);

                            if (!is_held)
                            {
                                memcpy(frozen_buf, audio_buf[ready_buf], CAPTURE_SAMPLES * sizeof(WORD));
                                has_frozen_data = TRUE;
                                RefreshScopeDisplay();
                            }
                        }
                    }
                }

                sigs = received & ~ahi_sig;
            }

            set(wnd, MUIA_Window_Open, FALSE);
            CleanupAHI();
        }
        MUI_DisposeObject(app);
    }

    if (mcc_scope)
        MUI_DeleteCustomClass(mcc_scope);

cleanup_libs:
    if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
    if (GfxBase) CloseLibrary((struct Library *)GfxBase);
    if (MUIMasterBase) CloseLibrary(MUIMasterBase);
    return 0;
}
