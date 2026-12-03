// SPDX-FileCopyrightText: 2023 Taskscape Ltd
// SPDX-License-Identifier: GPL-2.0-or-later

#include "precomp.h"
#include "utf8gui.h" // toolbar caption measurement and painting must match UTF-8 tooltip text

#include "bitmap.h"
#include "toolbar.h"
#include "svg.h"

//*****************************************************************************
//
// CToolBar
//

#define TB_SP_WIDTH 6 // separator width

#define TB_TEXT_TB 3

void CToolBar::SetFont()
{
    CALL_STACK_MESSAGE1("CToolBar::SetFont()");
    BOOL changed = FALSE;
    FontHeight = 0;

    if (Style & TLB_STYLE_TEXT)
    {
        HFont = EnvFont;

        HDC hDC = HANDLES(GetDC(NULL));
        TEXTMETRIC tm;
        HFONT hOldFont = (HFONT)SelectObject(hDC, HFont);
        GetTextMetrics(hDC, &tm);
        FontHeight = tm.tmHeight;
        SelectObject(hDC, hOldFont);
        HANDLES(ReleaseDC(NULL, hDC));

        changed = TRUE;
    }
    if (changed)
    {
        DirtyItems = TRUE;
        if (HWindow != NULL)
            InvalidateRect(HWindow, NULL, FALSE);
    }
}

int CToolBar::SetHotItem(int index)
{
    CALL_STACK_MESSAGE2("CToolBar::SetHotItem(%d)", index);
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return -1;
    }
    if (index == HotIndex)
        return HotIndex;
    int oldHotIndex = HotIndex;
    HotIndex = index;
    if (oldHotIndex != -1)
        DrawItem(oldHotIndex);
    if (HotIndex != -1)
        DrawItem(HotIndex);

    if (InserMarkIndex != -1)
    {
        HDC hDC = HANDLES(GetDC(HWindow));
        DrawInsertMark(hDC);
        HANDLES(ReleaseDC(HWindow, hDC));
    }
    return oldHotIndex;
}

int CToolBar::HitTest(int xPos, int yPos)
{
    CALL_STACK_MESSAGE_NONE
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return -1;
    }
    BOOL vertical = (Style & TLB_STYLE_VERTICAL) != 0;
    if (xPos >= 0 && xPos <= Width && yPos >= 0 && yPos < Height)
    {
        int i;
        for (i = 0; i < Items.Count; i++)
        {
            CToolBarItem* item = Items[i];
            if (item->Style & TLBI_STYLE_SEPARATOR)
                continue;
            if (vertical)
            {
                int xOffset = (Width - item->Width) / 2;
                if (yPos >= item->Offset && yPos < item->Offset + item->Height &&
                    xPos >= xOffset && xPos < xOffset + item->Width)
                {
                    return i;
                }
            }
            else
            {
                int yOffset = (Height - item->Height) / 2;
                if (xPos >= item->Offset && xPos < item->Offset + item->Width &&
                    yPos >= yOffset && yPos < yOffset + item->Height)
                {
                    return i;
                }
            }
        }
    }
    return -1;
}

BOOL CToolBar::HitTest(int xPos, int yPos, int& index, BOOL& dropDown)
{
    CALL_STACK_MESSAGE_NONE
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return FALSE;
    }
    BOOL vertical = (Style & TLB_STYLE_VERTICAL) != 0;
    Refresh();
    // Keep the dropdown hit target synchronized with its size-dependent visual inset.
    int separatedDropPadding = max(2, (int)Padding.IconLeft / 2);
    int separatedDropWidth = SVGArrowDropDown.GetWidth() + 2 * separatedDropPadding;
    if (xPos >= 0 && xPos <= Width && yPos >= 0 && yPos < Height)
    {
        int i;
        for (i = 0; i < Items.Count; i++)
        {
            CToolBarItem* item = Items[i];
            if (vertical)
            {
                if (item->Style & TLBI_STYLE_SEPARATOR)
                    item->Width = Width - 2;
                int xOffset = (Width - item->Width) / 2;
                if (yPos >= item->Offset && yPos < item->Offset + item->Height &&
                    xPos >= xOffset && xPos < xOffset + item->Width)
                {
                    if ((item->Style & TLBI_STYLE_SEPARATEDROPDOWN) &&
                        xPos >= item->Offset + item->Width - separatedDropWidth)
                        dropDown = TRUE;
                    else
                        dropDown = FALSE;
                    index = i;
                    return TRUE;
                }
            }
            else
            {
                if (item->Style & TLBI_STYLE_SEPARATOR)
                    item->Height = Height - 2 * Padding.ToolBarVertical; // the separator has no height set - I will do it now
                int yOffset = (Height - item->Height) / 2;
                if (xPos >= item->Offset && xPos < item->Offset + item->Width &&
                    yPos >= yOffset && yPos < yOffset + item->Height)
                {
                    if ((item->Style & TLBI_STYLE_SEPARATEDROPDOWN) &&
                        xPos >= item->Offset + item->Width - separatedDropWidth)
                        dropDown = TRUE;
                    else
                        dropDown = FALSE;
                    index = i;
                    return TRUE;
                }
            }
        }
    }
    return FALSE;
}

BOOL CToolBar::InsertMarkHitTest(int xPos, int yPos, int& index, BOOL& after)
{
    CALL_STACK_MESSAGE5("CToolBar::InsertMarkHitTest(%d, %d, %d, %d)", xPos,
                        yPos, index, after);
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return FALSE;
    }
    if (yPos >= 0 && yPos < Height)
    {
        CToolBarItem* item = NULL;
        int i;
        for (i = 0; i < Items.Count; i++)
        {
            item = Items[i];
            if (item->Style & TLBI_STYLE_SEPARATOR)
                item->Height = Height - 2 * Padding.ToolBarVertical; // the separator has no height set - I will do it now
            int yOffset = (Height - item->Height) / 2;
            if (xPos >= item->Offset && xPos < item->Offset + item->Width &&
                yPos >= yOffset && yPos < yOffset + item->Height)
            {
                int margin = 6;
                int iconSize = GetIconSizeForSystemDPI(ICONSIZE_16);
                if (item->Width < iconSize)
                    margin = 3;
                index = i;
                if (xPos <= item->Offset + margin)
                {
                    if (index > 0)
                    {
                        // preferentially return that we are past the previous item (eliminates flickering)
                        index--;
                        after = TRUE;
                    }
                    else
                        after = FALSE;
                    return TRUE;
                }
                if (xPos >= item->Offset + item->Width - margin)
                {
                    after = TRUE;
                    return TRUE;
                }
                // the point lies over the button, but not close enough to its edge
                return FALSE;
            }
        }
        if (item == NULL)
        {
            // no item
            index = -1;
            after = FALSE;
            return TRUE;
        }
        if (xPos >= item->Offset + item->Width)
        {
            // past the last item
            index = Items.Count - 1;
            after = TRUE;
            return TRUE;
        }
    }
    return FALSE;
}

void CToolBar::SetInsertMark(int index, BOOL after)
{
    CALL_STACK_MESSAGE3("CToolBar::SetInsertMark(%d, %d)", index, after);
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return;
    }
    if (InserMarkIndex != index || InserMarkAfter != after)
    {
        HDC hDC = HANDLES(GetDC(HWindow));
        InserMarkIndex = index;
        InserMarkAfter = after;
        DrawAllItems(hDC);
        HANDLES(ReleaseDC(HWindow, hDC));
    }
}

BOOL CToolBar::Refresh()
{
    CALL_STACK_MESSAGE1("CToolBar::Refresh()");
    if (!DirtyItems || HWindow == NULL)
        return FALSE;
    BOOL vertical = (Style & TLB_STYLE_VERTICAL) != 0;
    // Derive every surrounding gap from the icon inset so all three configured sizes share one visual rhythm.
    int separatorWidth = max(TB_SP_WIDTH, 2 * (int)Padding.IconLeft);
    int iconVerticalPadding = (int)Padding.IconLeft + 1;
    int separatedDropPadding = max(2, (int)Padding.IconLeft / 2);
    int offset = 0;
    int maxWidth = 0;
    int maxHeight = 0;
    HFONT hOldFont = NULL;
    if (Style & TLB_STYLE_TEXT)
        hOldFont = (HFONT)SelectObject(CacheBitmap->HMemDC, HFont);
    int i;
    for (i = 0; i < Items.Count; i++)
    {
        CToolBarItem* item = Items[i];
        if (item->Style & TLBI_STYLE_SEPARATOR)
        {
            if (vertical)
                item->Height = separatorWidth;
            else
                item->Width = separatorWidth;
        }
        else
        {
            // determine width from contents

            int textWidth = 0;

            BOOL iconPresent = FALSE;
            BOOL textPresent = FALSE;
            BOOL innerDropPresent = FALSE;
            BOOL outterDropPresent = FALSE;

            if ((Style & TLB_STYLE_IMAGE) && (item->HIcon != NULL || item->ImageIndex != -1))
                iconPresent = TRUE;

            if (!vertical && (Style & TLB_STYLE_TEXT) && (item->Style & TLBI_STYLE_SHOWTEXT) && item->Text != NULL && *item->Text != 0)
            {
                // if the item contains text, measure it
                RECT r;
                r.left = 0;
                r.top = 0;
                r.right = 0;
                r.bottom = 0;
                DWORD noPrefix = item->Style & TLBI_STYLE_NOPREFIX ? DT_NOPREFIX : 0;
                DrawTextUtf8(CacheBitmap->HMemDC, item->Text, item->TextLen,
                         &r, DT_NOCLIP | DT_LEFT | DT_SINGLELINE | noPrefix | DT_CALCRECT);
                textWidth = r.right;
                textPresent = TRUE;
            }

            if (!vertical && (item->Style & TLBI_STYLE_WHOLEDROPDOWN))
                innerDropPresent = TRUE;

            if (!vertical && (item->Style & TLBI_STYLE_SEPARATEDROPDOWN))
                outterDropPresent = TRUE;

            int width = 1; // left edge
            int height = 0;

            if (iconPresent)
            {
                width += Padding.IconLeft;
                item->IconX = width;

                // Direct icons use the same established cell dimensions as image-index-backed buttons.
                int defaultIconSize = GetIconSizeForSystemDPI(ICONSIZE_16);
                int imgW = item->HIcon != NULL ? (ImageWidth > 0 ? ImageWidth : defaultIconSize) : ImageWidth;
                int imgH = item->HIcon != NULL ? (ImageHeight > 0 ? ImageHeight : defaultIconSize) : ImageHeight;

                width += imgW + Padding.IconRight;
                height = max(height, iconVerticalPadding + imgH + iconVerticalPadding);
            }

            if (textPresent)
            {
                if (iconPresent)
                {
                    width -= Padding.IconRight;
                    width += Padding.ButtonIconText;
                }
                else
                    width += Padding.TextLeft;

                item->TextX = width;
                width += textWidth;
                if (!innerDropPresent)
                    width += Padding.TextRight;
                else
                    width += 3;
                height = max(height, TB_TEXT_TB + FontHeight + TB_TEXT_TB);
            }

            if (innerDropPresent)
            {
                item->InnerX = width;
                width += SVGArrowDropDown.GetWidth() + Padding.TextRight;
            }
            width++; // right edge

            if (outterDropPresent)
            {
                if (!(item->Style & TLBI_STYLE_FIXEDWIDTH))
                {
                    item->OutterX = width + separatedDropPadding;
                    width += separatedDropPadding + SVGArrowDropDown.GetWidth() + separatedDropPadding;
                }
                else
                    item->OutterX = width - (separatedDropPadding + SVGArrowDropDown.GetWidth() + separatedDropPadding); // subtract this from the item width
            }

            // Center only the visible icon/text group for opted-in fixed-width command slots.
            if (!vertical && CenterContent && (item->Style & TLBI_STYLE_FIXEDWIDTH))
            {
                // Measure the caption that fits the slot. The full UTF-8 width shifts the origin negative and clips a Polish glyph.
                if (textPresent)
                {
                    int budget = item->Width - item->TextX - (int)Padding.TextRight;
                    if (budget < textWidth)
                        textWidth = budget > 0 ? budget : 0;
                }
                int contentLeft = 0;
                int contentRight = 0;
                BOOL contentPresent = FALSE;
                if (iconPresent)
                {
                    int defaultIconSize = GetIconSizeForSystemDPI(ICONSIZE_16);
                    int imgW = item->HIcon != NULL ? (ImageWidth > 0 ? ImageWidth : defaultIconSize) : ImageWidth;
                    contentLeft = item->IconX;
                    contentRight = item->IconX + imgW;
                    contentPresent = TRUE;
                }
                if (textPresent)
                {
                    contentLeft = contentPresent ? min(contentLeft, item->TextX) : item->TextX;
                    contentRight = contentPresent ? max(contentRight, item->TextX + textWidth) : item->TextX + textWidth;
                    contentPresent = TRUE;
                }
                if (contentPresent && contentRight > contentLeft)
                {
                    int contentOffset = (item->Width - (contentRight - contentLeft)) / 2 - contentLeft;
                    if (iconPresent)
                        item->IconX += contentOffset;
                    if (textPresent)
                        item->TextX += contentOffset;
                }
            }

            if (!(item->Style & TLBI_STYLE_FIXEDWIDTH))
                item->Width = width;
            item->Height = height;
        }
        item->Offset = offset;
        maxWidth = max(maxWidth, item->Width);
        maxHeight = max(maxHeight, item->Height);
        offset += vertical ? item->Height : item->Width;
    }
    if (hOldFont != NULL)
        SelectObject(CacheBitmap->HMemDC, hOldFont);
    CacheBitmap->Enlarge(maxWidth, maxHeight);
    DirtyItems = FALSE; // I must set this before the paint so that recursion does not occur

    if (HWindow != NULL)
    {
        InvalidateRect(HWindow, NULL, FALSE);
        UpdateWindow(HWindow);
        return TRUE;
    }
    else
        return FALSE;
}

void CToolBar::DrawDropDown(HDC hDC, int x, int y, BOOL grayed)
{
    CALL_STACK_MESSAGE_NONE
    SVGArrowDropDown.AlphaBlend(hDC,
                                x,
                                y,
                                -1, -1,
                                grayed ? SVGSTATE_DISABLED : SVGSTATE_ENABLED);
}

void CToolBar::DrawItem(int index)
{
    CALL_STACK_MESSAGE2("CToolBar::DrawItem(%d)", index);
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return;
    }
    if (Refresh())
        return; // if everything was repainted, nothing else needs to be done

    HDC hDC = HANDLES(GetDC(HWindow));
    DrawItem(hDC, index);
    HANDLES(ReleaseDC(HWindow, hDC));
}

// Draws one tool-bar item (button, separator, or text) at its stored offset:
// clears the background, paints pressed/checked/hot states with themed edges,
// centers the icon (or text for text items) per vertical/horizontal layout.
// Index validity is guarded - stale repaints have crashed here before.
void CToolBar::DrawItem(HDC hDC, int index)
{
    CALL_STACK_MESSAGE_NONE
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return;
    }
    if (index < 0 || index >= Items.Count)
    {
        // we hit several pitfalls in CToolBar::DrawItem
        TRACE_E("index=" << index << " Items.Count=" << Items.Count);
        return;
    }
    BOOL vertical = (Style & TLB_STYLE_VERTICAL) != 0;

    CToolBarItem* item = Items[index];
    int width = item->Width;
    int height = item->Height;
    int centerOffset;
    if (vertical)
        centerOffset = (Width - width) / 2;
    else
        centerOffset = (Height - height) / 2;

    //  TRACE_I("TB DrawItem index:"<<index<<" x:"<<item->Offset);

    // fill the area with the background color
    RECT r1;
    r1.left = 0;
    r1.top = 0;
    if (vertical)
    {
        r1.right = Width;
        r1.bottom = height;
    }
    else
    {
        r1.right = width;
        r1.bottom = Height;
    }
    FillRect(CacheBitmap->HMemDC, &r1, HDialogBrush);

    if (item->Style & TLBI_STYLE_SEPARATOR)
    {
        if (vertical)
        {
            int y = height / 2 - 1;
            HPEN hOldPen = (HPEN)SelectObject(CacheBitmap->HMemDC, BtnShadowPen);
            MoveToEx(CacheBitmap->HMemDC, 1, y, NULL);
            LineTo(CacheBitmap->HMemDC, Width - 1, y);
            SelectObject(CacheBitmap->HMemDC, BtnHilightPen);
            MoveToEx(CacheBitmap->HMemDC, 1, y + 1, NULL);
            LineTo(CacheBitmap->HMemDC, Width - 1, y + 1);
            SelectObject(CacheBitmap->HMemDC, hOldPen);
        }
        else
        {
            int x = width / 2 - 1;
            HPEN hOldPen = (HPEN)SelectObject(CacheBitmap->HMemDC, BtnShadowPen);
            MoveToEx(CacheBitmap->HMemDC, x, 1, NULL);
            LineTo(CacheBitmap->HMemDC, x, Height - 1);
            SelectObject(CacheBitmap->HMemDC, BtnHilightPen);
            MoveToEx(CacheBitmap->HMemDC, x + 1, 1, NULL);
            LineTo(CacheBitmap->HMemDC, x + 1, Height - 1);
            SelectObject(CacheBitmap->HMemDC, hOldPen);
        }
    }
    else
    {
        int imgW = 0;
        int imgH = 0;
        BOOL iconPresent = FALSE;
        BOOL textPresent = FALSE;
        BOOL innerDropPresent = FALSE;
        BOOL outterDropPresent = FALSE;
        if ((Style & TLB_STYLE_IMAGE) && (item->HIcon != NULL || item->ImageIndex != -1))
        {
            iconPresent = TRUE;
            if (item->HIcon != NULL)
            {
                // Direct icons scale with this toolbar's image list, falling back only for list-less controls.
                int defaultIconSize = GetIconSizeForSystemDPI(ICONSIZE_16);
                imgW = ImageWidth > 0 ? ImageWidth : defaultIconSize;
                imgH = ImageHeight > 0 ? ImageHeight : defaultIconSize;
            }
            else
            {
                if (HImageList == NULL)
                    TRACE_E("CToolBar::DrawItem HImageList is not assigned.");

                imgW = ImageWidth;
                imgH = ImageHeight;
            }
        }
        if (!vertical && (Style & TLB_STYLE_TEXT) && (item->Style & TLBI_STYLE_SHOWTEXT) && item->Text != NULL && *item->Text != 0)
            textPresent = TRUE;
        if (!vertical && (item->Style & TLBI_STYLE_WHOLEDROPDOWN))
            innerDropPresent = TRUE;
        if (!vertical && (item->Style & TLBI_STYLE_SEPARATEDROPDOWN))
            outterDropPresent = TRUE;

        // Use the same scalable dropdown width for layout, hit testing, and pressed-state borders.
        int separatedDropPadding = max(2, (int)Padding.IconLeft / 2);
        int separatedDropWidth = SVGArrowDropDown.GetWidth() + 2 * separatedDropPadding;

        RECT r;
        r.left = 0;
        r.top = centerOffset;
        r.right = width;
        r.bottom = r.top + height;

        BOOL bodyDown = FALSE; // is the body pressed ?
        BOOL dropDown = FALSE; // is the drop down pressed?
        BOOL checked = FALSE;
        BOOL grayed = !Customizing && (item->State & TLBI_STATE_GRAYED);
        if (HelpMode && HotIndex == index)
            grayed = FALSE; // in helpmode even disabled items are highlighted

        // draw the frame
        if (!grayed && ((HotIndex == index || item->State & TLBI_STATE_CHECKED) || (item->State & TLBI_STATE_PRESSED)))
        {
            if (outterDropPresent)
                r.right -= separatedDropWidth;

            bodyDown = !Customizing && ((item->State & TLBI_STATE_PRESSED) || (item->State & TLBI_STATE_CHECKED));
            dropDown = !Customizing && (item->State & TLBI_STATE_DROPDOWNPRESSED);

            if (bodyDown && (item->State & TLBI_STATE_CHECKED))
            {
                if (HotIndex != index)
                {
                    // dithered pressed background
                    SetBrushOrgEx(CacheBitmap->HMemDC, 0, r.top, NULL);
                    HBRUSH hOldBrush = (HBRUSH)SelectObject(CacheBitmap->HMemDC, HDitherBrush);
                    int oldTextColor = SetTextColor(CacheBitmap->HMemDC, GetSysColor(COLOR_BTNFACE));
                    int oldBkColor = SetBkColor(CacheBitmap->HMemDC, GetSysColor(COLOR_3DHILIGHT));
                    PatBlt(CacheBitmap->HMemDC, r.left + 1, r.top + 1,
                           r.right - r.left - 2, r.bottom - r.top - 2, PATCOPY);
                    SetTextColor(CacheBitmap->HMemDC, oldTextColor);
                    SetBkColor(CacheBitmap->HMemDC, oldBkColor);
                    SelectObject(CacheBitmap->HMemDC, hOldBrush);
                }
                checked = TRUE;
            }

            // frame around the body
            DWORD mode = bodyDown ? BDR_SUNKENOUTER : BDR_RAISEDINNER;
            DrawEdge(CacheBitmap->HMemDC, &r, mode, BF_RECT);

            if (HotIndex == index && outterDropPresent)
            {
                // frame around the drop down
                r.left = r.right;
                r.right = width;
                mode = dropDown ? BDR_SUNKENOUTER : BDR_RAISEDINNER;
                DrawEdge(CacheBitmap->HMemDC, &r, mode, BF_RECT);
            }
        }

        if (iconPresent)
        {
            if (grayed)
            {
                // draw either with background (faster) or transparently when checked
                int offset = bodyDown ? 1 : 0;
                int x = item->IconX + offset;
                int y = centerOffset + (item->Height - imgH) / 2 + offset;
                if (item->HIcon != NULL)
                    DrawIconEx(CacheBitmap->HMemDC, x, y, item->HIcon, imgW, imgH, 0, NULL, DI_NORMAL);
                else
                {
                    HIMAGELIST hImageList = HImageList;
                    ImageList_Draw(hImageList, item->ImageIndex, CacheBitmap->HMemDC,
                                   x, y, checked ? ILD_TRANSPARENT : ILD_NORMAL);
                }
                if (item->HOverlay != NULL)
                    DrawIconEx(CacheBitmap->HMemDC, x, y, item->HOverlay, imgW, imgH, 0, NULL, DI_NORMAL);
            }
            else
            {
                // draw either with background (faster) or transparently when checked
                int offset = bodyDown ? 1 : 0;
                int x = item->IconX + offset;
                int y = centerOffset + (item->Height - imgH) / 2 + offset;
                if (item->HIcon != NULL)
                    DrawIconEx(CacheBitmap->HMemDC, x, y, item->HIcon, imgW, imgH, 0, NULL, DI_NORMAL);
                else
                {
                    HIMAGELIST hImageList = HHotImageList ? HHotImageList : HImageList;
                    //if (HHotImageList != NULL && (bodyDown || HotIndex == index))
                    //  hImageList = HHotImageList;

                    ImageList_Draw(hImageList, item->ImageIndex, CacheBitmap->HMemDC,
                                   x, y, checked ? ILD_TRANSPARENT : ILD_NORMAL);
                    //          if (!checked)
                    //          {
                    //            COLORREF bkC = ImageList_GetBkColor(hImageList);
                    //          }
                }
                if (item->HOverlay != NULL)
                    DrawIconEx(CacheBitmap->HMemDC, x, y, item->HOverlay, imgW, imgH, 0, NULL, DI_NORMAL);
            }
        }

        if (textPresent)
        {
            int offset = bodyDown ? 1 : 0;
            r.left = item->TextX + offset;
            r.right = width + offset;
            r.top = centerOffset + offset;
            r.bottom = r.top + item->Height;
            DWORD noPrefix = item->Style & TLBI_STYLE_NOPREFIX ? DT_NOPREFIX : 0;
            // Fixed slots ellipsize on character boundaries. DT_NOCLIP drew past the button and sliced multibyte Polish letters.
            DWORD clip = item->Style & TLBI_STYLE_FIXEDWIDTH ? DT_END_ELLIPSIS : DT_NOCLIP;
            if (item->Style & TLBI_STYLE_FIXEDWIDTH)
            {
                r.right = width - (int)Padding.TextRight;
                if (r.right < r.left)
                    r.right = r.left;
            }
            HFONT hOldFont = (HFONT)SelectObject(CacheBitmap->HMemDC, HFont);
            int oldBkMode = SetBkMode(CacheBitmap->HMemDC, TRANSPARENT);
            if (grayed)
            {
                RECT textR2 = r;
                textR2.left++;
                textR2.top++;
                textR2.right++;
                textR2.bottom++;
                SetTextColor(CacheBitmap->HMemDC, GetSysColor(COLOR_BTNHILIGHT));
                DrawTextUtf8(CacheBitmap->HMemDC, item->Text, item->TextLen,
                         &textR2, noPrefix | clip | DT_LEFT | DT_SINGLELINE | DT_VCENTER);
                SetTextColor(CacheBitmap->HMemDC, GetSysColor(COLOR_BTNSHADOW));
            }
            else
                SetTextColor(CacheBitmap->HMemDC, GetSysColor(COLOR_BTNTEXT));
            DrawTextUtf8(CacheBitmap->HMemDC, item->Text, item->TextLen, &r,
                     noPrefix | clip | DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            SetBkMode(CacheBitmap->HMemDC, oldBkMode);
            if (hOldFont != NULL)
                SelectObject(CacheBitmap->HMemDC, hOldFont);
        }

        if (innerDropPresent || outterDropPresent)
        {
            int y = 1 + centerOffset + (height - SVGArrowDropDown.GetHeight()) / 2;
            if (innerDropPresent)
            {
                int offset = 0;
                if (!grayed && bodyDown)
                    offset = 1;
                DrawDropDown(CacheBitmap->HMemDC, item->InnerX + offset, y + offset, grayed);
            }
            if (outterDropPresent)
            {
                int offset = 0;
                if (!grayed && dropDown)
                    offset = 1;
                // here we will only move down - there is little space
                DrawDropDown(CacheBitmap->HMemDC, item->OutterX, y + offset, grayed);
            }
        }
    }
    if (vertical)
        BitBlt(hDC, 0, item->Offset, Width, height, CacheBitmap->HMemDC, 0, 0, SRCCOPY);
    else
        BitBlt(hDC, item->Offset, 0, width, Height, CacheBitmap->HMemDC, 0, 0, SRCCOPY);
}

void CToolBar::DrawAllItems(HDC hDC)
{
    CALL_STACK_MESSAGE1("CToolBar::DrawAllItems()");
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return;
    }
    if (Refresh())
        return; // if everything was repainted, nothing else needs to be done

    BOOL vertical = (Style & TLB_STYLE_VERTICAL) != 0;

    int start = 0;
    int end = Width;

    RECT clipRect;
    int clipRectType = GetClipBox(hDC, &clipRect);
    if (clipRectType == SIMPLEREGION || clipRectType == COMPLEXREGION)
    {
        if (vertical)
        {
            start = clipRect.top;
            end = clipRect.bottom;
        }
        else
        {
            start = clipRect.left;
            end = clipRect.right;
        }
    }
    int offset = 0;
    int length;

    int i;
    for (i = 0; i < Items.Count; i++)
    {
        CToolBarItem* item = Items[i];
        offset = item->Offset;
        if (vertical)
        {
            length = item->Height;
            if (offset < Height &&
                !((offset < start && offset + length <= start) || (offset >= end && offset + length > end)))
                DrawItem(hDC, i);
        }
        else
        {
            length = item->Width;
            if (offset < Width &&
                !((offset < start && offset + length <= start) || (offset >= end && offset + length > end)))
                DrawItem(hDC, i);
        }
        offset += length;
    }
    // erase the rest at the end
    if (vertical)
    {
        if (offset < Height)
        {
            length = Height;
            if (!((offset < start && offset + length <= start) || (offset >= end && offset + length > end)))
            {
                RECT r;
                r.left = 0;
                r.top = offset;
                r.right = Width;
                r.bottom = offset + length;
                FillRect(hDC, &r, HDialogBrush);
            }
        }
    }
    else
    {
        if (offset < Width)
        {
            length = Width;
            if (!((offset < start && offset + length <= start) || (offset >= end && offset + length > end)))
            {
                RECT r;
                r.left = offset;
                r.top = 0;
                r.right = offset + length;
                r.bottom = Height;
                FillRect(hDC, &r, HDialogBrush);
            }
        }
    }
    if (InserMarkIndex != -1)
        DrawInsertMark(hDC);
}

void CToolBar::DrawInsertMark(HDC hDC)
{
    CALL_STACK_MESSAGE1("CToolBar::DrawInsertMark()");
    if (HWindow == NULL)
    {
        TRACE_E("HWindow == NULL");
        return;
    }
    if (InserMarkIndex == -1)
        return;
    int x = 0;
    // determine the position
    if (InserMarkIndex >= 0 && InserMarkIndex < Items.Count)
    {
        CToolBarItem* item = Items[InserMarkIndex];
        x = item->Offset;
        if (InserMarkAfter)
            x += item->Width;
    }
    x -= 1;
    HPEN hPen = HANDLES(CreatePen(PS_SOLID, 0, RGB(0, 0, 0)));
    HPEN hOldPen = (HPEN)SelectObject(hDC, hPen);
    // top two horizontal lines
    MoveToEx(hDC, x - 2, 0, NULL);
    LineTo(hDC, x + 4, 0);
    MoveToEx(hDC, x - 1, 1, NULL);
    LineTo(hDC, x + 3, 1);
    // two vertical lines
    MoveToEx(hDC, x, 2, NULL);
    LineTo(hDC, x, Height - 2);
    MoveToEx(hDC, x + 1, 2, NULL);
    LineTo(hDC, x + 1, Height - 2);
    // bottom two horizontal lines
    MoveToEx(hDC, x - 1, Height - 2, NULL);
    LineTo(hDC, x + 3, Height - 2);
    MoveToEx(hDC, x - 2, Height - 1, NULL);
    LineTo(hDC, x + 4, Height - 1);
    SelectObject(hDC, hOldPen);
    HANDLES(DeleteObject(hPen));
}
