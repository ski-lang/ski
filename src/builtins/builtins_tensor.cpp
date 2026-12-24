#include "builtins_tensor_internal.h"

using namespace tensor_builtin;

const char *tensor_builtin_name(int functype) {
    switch (functype) {
        case B_tensor_zeros: return "std.tensor.zeros";
        case B_tensor_full: return "std.tensor.full";
        case B_tensor_from_list: return "std.tensor.from_list";
        case B_tensor_copy: return "std.tensor.copy";
        case B_tensor_shape: return "std.tensor.shape";
        case B_tensor_rank: return "std.tensor.rank";
        case B_tensor_dtype: return "std.tensor.dtype";
        case B_tensor_dtype_name: return "std.tensor.dtype_name";
        case B_tensor_dtype_from_string:
            return "std.tensor.dtype_from_string";
        case B_tensor_strides: return "std.tensor.strides";
        case B_tensor_numel: return "std.tensor.numel";
        case B_tensor_is_contiguous: return "std.tensor.is_contiguous";
        case B_tensor_get: return "std.tensor.get";
        case B_tensor_set: return "std.tensor.set";
        case B_tensor_set_many: return "std.tensor.set_many";
        case B_tensor_set_slice: return "std.tensor.set_slice";
        case B_tensor_set_at: return "std.tensor.set_at";
        case B_tensor_set_many_at: return "std.tensor.set_many_at";
        case B_tensor_get_pair: return "std.tensor.get_pair";
        case B_tensor_set_pair: return "std.tensor.set_pair";
        case B_tensor_real: return "std.tensor.real";
        case B_tensor_imag: return "std.tensor.imag";
        case B_tensor_conj: return "std.tensor.conj";
        case B_tensor_from_parts: return "std.tensor.from_parts";
        case B_tensor_bmm: return "std.tensor.bmm";
        case B_tensor_broadcast_to: return "std.tensor.broadcast_to";
        case B_tensor_concat: return "std.tensor.concat";
        case B_tensor_split: return "std.tensor.split";
        case B_tensor_gather: return "std.tensor.gather";
        case B_tensor_quantize_symmetric:
            return "std.tensor.quantize_symmetric";
        case B_tensor_quantize_symmetric_axis:
            return "std.tensor.quantize_symmetric_axis";
        case B_tensor_dequantize_symmetric:
            return "std.tensor.dequantize_symmetric";
        case B_tensor_unfold2d: return "std.tensor.unfold2d";
        case B_tensor_matmul_i8_scaled:
            return "std.tensor.matmul_i8_scaled";
        case B_tensor_conv2d_i8_scaled:
            return "std.tensor.conv2d_i8_scaled";
        case B_tensor_set_threads:
            return "std.tensor.set_threads";
        case B_tensor_threads:
            return "std.tensor.threads";
        case B_tensor_sum_axis: return "std.tensor.sum_axis";
        case B_tensor_mean_axis: return "std.tensor.mean_axis";
        case B_tensor_min_axis: return "std.tensor.min_axis";
        case B_tensor_max_axis: return "std.tensor.max_axis";
        case B_tensor_argmax: return "std.tensor.argmax";
        case B_tensor_argmin: return "std.tensor.argmin";
        case B_tensor_argmax_axis: return "std.tensor.argmax_axis";
        case B_tensor_argmin_axis: return "std.tensor.argmin_axis";
        case B_tensor_cross_entropy:
            return "std.tensor.cross_entropy";
        case B_tensor_add_bias:
            return "std.tensor.add_bias";
        case B_tensor_lerp_assign:
            return "std.tensor.lerp_assign";
        case B_tensor_mul_add:
            return "std.tensor.mul_add";
        case B_tensor_scale_add:
            return "std.tensor.scale_add";
        case B_tensor_matmul_epilogue:
            return "std.tensor.matmul_epilogue";
        case B_tensor_layer_norm:
            return "std.tensor.layer_norm";
        case B_tensor_rms_norm:
            return "std.tensor.rms_norm";
        case B_tensor_sum_squares:
            return "std.tensor.sum_squares";
        case B_tensor_max_abs:
            return "std.tensor.max_abs";
        case B_tensor_attention:
            return "std.tensor.attention";
        case B_tensor_attention_backward:
            return "std.tensor.attention_backward";
        case B_tensor_permute: return "std.tensor.permute";
        case B_tensor_squeeze: return "std.tensor.squeeze";
        case B_tensor_unsqueeze: return "std.tensor.unsqueeze";
        case B_tensor_slice_multi: return "std.tensor.slice_multi";
        case B_tensor_at: return "std.tensor.at";
        case B_tensor_take: return "std.tensor.take";
        case B_tensor_abs: return "std.tensor.abs";
        case B_tensor_sqrt: return "std.tensor.sqrt";
        case B_tensor_exp: return "std.tensor.exp";
        case B_tensor_log: return "std.tensor.log";
        case B_tensor_tanh: return "std.tensor.tanh";
        case B_tensor_sin: return "std.tensor.sin";
        case B_tensor_cos: return "std.tensor.cos";
        case B_tensor_pow: return "std.tensor.pow";
        case B_tensor_where: return "std.tensor.where";
        case B_tensor_clamp: return "std.tensor.clamp";
        case B_tensor_to_bytes: return "std.tensor.to_bytes";
        case B_tensor_from_bytes: return "std.tensor.from_bytes";
        case B_tensor_rand: return "std.tensor.rand";
        case B_tensor_randn: return "std.tensor.randn";
        case B_tensor_randint: return "std.tensor.randint";
        case B_tensor_seed: return "std.tensor.seed";
        case B_tensor_sort: return "std.tensor.sort";
        case B_tensor_argsort: return "std.tensor.argsort";
        case B_tensor_top_k: return "std.tensor.top_k";
        case B_tensor_to_list: return "std.tensor.to_list";
        case B_tensor_slice: return "std.tensor.slice";
        case B_tensor_transpose: return "std.tensor.transpose";
        case B_tensor_reshape: return "std.tensor.reshape";
        case B_tensor_contiguous: return "std.tensor.contiguous";
        case B_tensor_astype: return "std.tensor.astype";
        case B_tensor_add: return "std.tensor.add";
        case B_tensor_sub: return "std.tensor.sub";
        case B_tensor_mul: return "std.tensor.mul";
        case B_tensor_div: return "std.tensor.div";
        case B_tensor_neg: return "std.tensor.neg";
        case B_tensor_scale: return "std.tensor.scale";
        case B_tensor_sum: return "std.tensor.sum";
        case B_tensor_mean: return "std.tensor.mean";
        case B_tensor_min: return "std.tensor.min";
        case B_tensor_max: return "std.tensor.max";
        case B_tensor_matmul: return "std.tensor.matmul";
        case B_tensor_equal: return "std.tensor.equal";
        case B_tensor_all_close: return "std.tensor.all_close";
        case B_tensor_call: return "std.tensor.call";
        case B_tensor_has_op: return "std.tensor.has_op";
        case B_tensor_ops: return "std.tensor.ops";
        case B_tensor_plugin_load: return "std.tensor.plugin_load";
        case B_tensor_plugin_unload: return "std.tensor.plugin_unload";
        case B_tensor_plugin_list: return "std.tensor.plugin_list";
        case B_tensor_bind: return "std.tensor.bind";
        case B_tensor_call_bound: return "std.tensor.call_bound";
        case B_tensor_op_close: return "std.tensor.op_close";
        case B_tensor_set_backend: return "std.tensor.set_backend";
        case B_tensor_clear_backend: return "std.tensor.clear_backend";
        case B_tensor_backend: return "std.tensor.backend";
        case B_tensor_backends: return "std.tensor.backends";
        case B_tensor_device: return "std.tensor.device";
        case B_tensor_devices: return "std.tensor.devices";
        case B_tensor_to_device: return "std.tensor.to_device";
        case B_tensor_cpu: return "std.tensor.cpu";
        case B_tensor_synchronize: return "std.tensor.synchronize";
        case B_tensor_backend_providers:
            return "std.tensor.backend_providers";
        case B_tensor_resolve_backend:
            return "std.tensor.resolve_backend";
        case B_tensor_from_raw_bytes: return "std.tensor.from_raw_bytes";
        case B_tensor_to_raw_bytes: return "std.tensor.to_raw_bytes";
        case B_tensor_eq: return "std.tensor.eq";
        case B_tensor_ne: return "std.tensor.ne";
        case B_tensor_lt: return "std.tensor.lt";
        case B_tensor_le: return "std.tensor.le";
        case B_tensor_gt: return "std.tensor.gt";
        case B_tensor_ge: return "std.tensor.ge";
        case B_tensor_logical_and: return "std.tensor.logical_and";
        case B_tensor_logical_or: return "std.tensor.logical_or";
        case B_tensor_logical_not: return "std.tensor.logical_not";
        case B_tensor_isnan: return "std.tensor.isnan";
        case B_tensor_isinf: return "std.tensor.isinf";
        case B_tensor_isfinite: return "std.tensor.isfinite";
        case B_tensor_floor: return "std.tensor.floor";
        case B_tensor_ceil: return "std.tensor.ceil";
        case B_tensor_round: return "std.tensor.round";
        case B_tensor_trunc: return "std.tensor.trunc";
        case B_tensor_sign: return "std.tensor.sign";
        case B_tensor_minimum: return "std.tensor.minimum";
        case B_tensor_maximum: return "std.tensor.maximum";
        case B_tensor_reciprocal: return "std.tensor.reciprocal";
        case B_tensor_rsqrt: return "std.tensor.rsqrt";
        case B_tensor_exp2: return "std.tensor.exp2";
        case B_tensor_log2: return "std.tensor.log2";
        case B_tensor_log10: return "std.tensor.log10";
        case B_tensor_fmod: return "std.tensor.fmod";
        case B_tensor_remainder: return "std.tensor.remainder";
        case B_tensor_pad: return "std.tensor.pad";
        case B_tensor_flip: return "std.tensor.flip";
        case B_tensor_roll: return "std.tensor.roll";
        case B_tensor_tile: return "std.tensor.tile";
        case B_tensor_stack: return "std.tensor.stack";
        case B_tensor_unbind: return "std.tensor.unbind";
        case B_tensor_nonzero: return "std.tensor.nonzero";
        case B_tensor_masked_select: return "std.tensor.masked_select";
        case B_tensor_scatter: return "std.tensor.scatter";
        case B_tensor_scatter_add: return "std.tensor.scatter_add";
        case B_tensor_index_put: return "std.tensor.index_put";
        case B_tensor_unique: return "std.tensor.unique";
        case B_tensor_searchsorted: return "std.tensor.searchsorted";
        case B_tensor_any: return "std.tensor.any";
        case B_tensor_all: return "std.tensor.all";
        case B_tensor_prod: return "std.tensor.prod";
        case B_tensor_count_nonzero: return "std.tensor.count_nonzero";
        default: return "tensor function";
    }
}


struct value_t *call_tensor_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype >= B_tensor_zeros && functype <= B_tensor_astype)
        return call_tensor_storage_builtin(functype, args);
    if (functype == B_tensor_dtype_name ||
        functype == B_tensor_dtype_from_string)
        return call_tensor_storage_builtin(functype, args);
    if (functype == B_tensor_device || functype == B_tensor_devices ||
        functype == B_tensor_to_device || functype == B_tensor_cpu ||
        functype == B_tensor_synchronize)
        return call_tensor_storage_builtin(functype, args);
    if (functype == B_tensor_get_pair || functype == B_tensor_set_pair ||
        functype == B_tensor_set_many || functype == B_tensor_set_slice ||
        functype == B_tensor_set_slice_in_place ||
        functype == B_tensor_set_at || functype == B_tensor_set_many_at ||
        functype == B_tensor_real || functype == B_tensor_imag ||
        functype == B_tensor_conj || functype == B_tensor_from_parts ||
        functype == B_tensor_bmm || functype == B_tensor_broadcast_to ||
        functype == B_tensor_concat || functype == B_tensor_split ||
        functype == B_tensor_gather ||
        functype == B_tensor_quantize_symmetric ||
        functype == B_tensor_quantize_symmetric_axis ||
        functype == B_tensor_dequantize_symmetric ||
        functype == B_tensor_unfold2d ||
        functype == B_tensor_matmul_i8_scaled ||
        functype == B_tensor_conv2d_i8_scaled)
        return call_tensor_storage_builtin(functype, args);
    if (functype == B_tensor_fill_in_place ||
        functype == B_tensor_add_assign ||
        functype == B_tensor_sub_assign ||
        functype == B_tensor_mul_assign ||
        functype == B_tensor_scale_assign ||
        functype == B_tensor_copy_from ||
        functype == B_tensor_div_assign ||
        functype == B_tensor_abs_assign ||
        functype == B_tensor_clamp_assign)
        return call_tensor_ops_builtin(functype, args);
    if (functype >= B_tensor_add && functype <= B_tensor_all_close)
        return call_tensor_ops_builtin(functype, args);
    if (functype == B_tensor_atan2)
        return call_tensor_ops_builtin(functype, args);
    if (functype >= B_tensor_sum_axis && functype <= B_tensor_top_k)
        return call_tensor_core_builtin(functype, args);
    if (functype >= B_tensor_from_raw_bytes &&
        functype <= B_tensor_count_nonzero)
        return call_tensor_core_builtin(functype, args);
    if (functype == B_tensor_set_threads || functype == B_tensor_threads)
        return call_tensor_core_builtin(functype, args);
    if (functype == B_tensor_call || functype == B_tensor_has_op ||
        functype == B_tensor_ops || functype == B_tensor_plugin_load ||
        functype == B_tensor_plugin_unload ||
        functype == B_tensor_plugin_list || functype == B_tensor_bind ||
        functype == B_tensor_call_bound || functype == B_tensor_op_close ||
        functype == B_tensor_set_backend ||
        functype == B_tensor_clear_backend || functype == B_tensor_backend ||
        functype == B_tensor_backends ||
        functype == B_tensor_backend_providers ||
        functype == B_tensor_resolve_backend)
        return call_tensor_ops_builtin(functype, args);
    yyerror("unknown built-in function %d", functype);
    return NULL;
}
