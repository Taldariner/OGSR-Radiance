-- GPU grass (r__grass_gpu 1): details_blend.normal with the VS that reads the blade pool (deffer_grass_gpu.vs)
local function resources(shader, t_base)
    shader:dx10cullmode (1)

    shader:dx10texture("s_base", t_base)
    shader:dx10texture("s_waves", "fx\\wind_wave")

    shader:dx10texture("s_benders", "$user$benders")
    shader:dx10texture("s_benders_aux", "$user$benders_aux")
    shader:dx10texture("s_benders_old", "$user$benders_old")
    shader:dx10texture("s_benders_aux_old", "$user$benders_aux_old")
    shader:dx10texture("s_grass_cover", "$user$grass_cover")

    shader:dx10sampler("smp_base")
    shader:dx10sampler("smp_linear")
    shader:dx10sampler("smp_linear2")
    shader:dx10sampler("smp_rtlinear")
end

-- The G-buffer of the view: only the pixels its depth pass left (DetailGPU::Render: the depth test EQUAL, no alpha test, early depth)
function normal (shader, t_base, t_second, t_detail)
    shader:begin("deffer_grass_gpu","deffer_grass_gpu")
    : fog (false)
    : zb (true, false)
    shader:dx10stencil (true, cmp_func.always,
                            255 , 127,
                            stencil_op.keep, stencil_op.replace, stencil_op.keep)
    shader:dx10stencil_ref (1)
    resources(shader, t_base)
end

-- The depth: the blades by their alpha test (before the G-buffer pass of the view; the shadow maps)
function l_special (shader, t_base, t_second, t_detail)
    shader:begin("deffer_grass_gpu","deffer_grass_gpu_depth")
    : fog (false)
    : zb (true, true)
    shader:dx10color_write_enable (false, false, false, false)
    resources(shader, t_base)
end
