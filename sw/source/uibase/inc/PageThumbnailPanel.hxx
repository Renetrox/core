/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */
#pragma once
#include <sfx2/childwin.hxx>

class SwPageThumbnailWrapper final : public SfxChildWindow
{
public:
    SwPageThumbnailWrapper(vcl::Window* pParent, sal_uInt16 nId,
                           SfxBindings& rBindings, SfxChildWinInfo& rInfo);
    SFX_DECL_CHILDWINDOW(SwPageThumbnailWrapper);
};

/* vim:set shiftwidth=4 softtabstop=4 expandtab: */
