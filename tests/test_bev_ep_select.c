/* test_bev_ep_select.c — FLOW_BEV_EP 映射纯函数单测（无 ORT 依赖） */
#include <stdio.h>
#include <string.h>
#include "bev_onnx_backend.h"

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); \
    ++fails; } } while (0)

int main(void) {
    CHECK(bev_onnx_ep_provider_name(NULL) == NULL);
    CHECK(bev_onnx_ep_provider_name("") == NULL);
    CHECK(bev_onnx_ep_provider_name("auto") == NULL);
    CHECK(bev_onnx_ep_provider_name("AUTO") == NULL);
    CHECK(strcmp(bev_onnx_ep_provider_name("cpu"),
                 "CPUExecutionProvider") == 0);
    CHECK(strcmp(bev_onnx_ep_provider_name("migraphx"),
                 "MIGraphXExecutionProvider") == 0);
    CHECK(strcmp(bev_onnx_ep_provider_name("ROCm"),
                 "ROCMExecutionProvider") == 0);
    CHECK(strcmp(bev_onnx_ep_provider_name("DML"),
                 "DmlExecutionProvider") == 0);
    CHECK(strcmp(bev_onnx_ep_provider_name("cuda"),
                 "CUDAExecutionProvider") == 0);
    /* 未知值必须显式拒绝（""），不许当 auto 静默落 CPU */
    CHECK(bev_onnx_ep_provider_name("tensorrt")[0] == '\0');
    CHECK(bev_onnx_ep_provider_name("gpu")[0] == '\0');
    CHECK(bev_onnx_ep_provider_name("migraphx-extra-long-value")[0] == '\0');
    if (fails) { fprintf(stderr, "%d FAIL\n", fails); return 1; }
    printf("bev_ep_select OK\n");
    return 0;
}
