/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All Rights Reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Launch-group entry of the yolo26m layer 57 library (gen/build_gen_grp.sh): the plain layer of ye_gen_up.cc plus
 * ye_gen_up_grp_launch. Kept out of ye_gen_up.cc so that the plain library's program is exactly the committed one
 * (a group launch in the same text leaks its group buffer into the plain program).
 ******************************************************************************/
#include "ye_gen_up.cc"
// -DYG_GRP (build_gen_grp.sh): a whole batch of n images in ONE launch group (__Runtime_plan_group_stride /
// __Runtime_plan_out_group, grp20_test_up.cc). x = n images back to back, YG_IN_BYTES apart (the image's own
// planes); zg = one group buffer of n images laid out [BD area][image][block] (YG_OUT_BLOCK bytes per block).
#define YG_IN_BYTES ((long)YG_CB * YG_IR * YG_IB)
#define YG_OUT_BYTES ((long)YG_CB * YG_OR * YG_OB)
void __Runtime_plan_group_stride(int n, void *base, size_t image);
void __Runtime_plan_out_group(void *base, size_t bytes);
void ye_gen_up_grp_launch(int8_t *x, int8_t *zg, int n, long stride) {
    aieSetDevice(0);
    aieArray device;
    device.nextMeshId = YG_MESH_ID;
    aieMesh mesh = device.partition({YG_COL0, YG_COL0 + 3, 0, 6}, 4, 4);
    __Runtime_plan_out_group(zg, (size_t)YG_OUT_BYTES); // one launch's output: the group buffer holds n of them
    __Runtime_plan_group_stride(n, x, (size_t)stride); // image stride of the batch (YG_IN_BYTES when copied)
    layer_up<<<mesh>>>(x, zg);
    __Runtime_plan_group_stride(0, 0, 0); // back to plain launches
    __Runtime_plan_out_group(0, 0);
}
