-- GPU grass (r__grass_gpu 1): details_blend.normal with the VS that reads the blade pool (deffer_grass_gpu.vs)
function normal (shader, t_base, t_second, t_detail)
    shader:begin("deffer_grass_gpu","deffer_grass_gpu")
    : fog (false)
    shader:dx10stencil (true, cmp_func.always,
                            255 , 127,
                            stencil_op.keep, stencil_op.replace, stencil_op.keep)
    shader:dx10stencil_ref (1)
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
