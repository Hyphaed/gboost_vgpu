/* Lists the VK_KHR_cooperative_matrix shapes of device 0. Result on RTX 5070 (2026-10-09): f16/bf16 16x16x16, 16x8x16, 16x8x8; no 8x8 and no f32 A/B, so Metal simdgroup_matrix (8x8) cannot map 1:1. Build: cc -o coopmat_shapes tools/coopmat_shapes.c -ldl */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <dlfcn.h>
static const char *ct(int t){switch(t){case VK_COMPONENT_TYPE_FLOAT16_KHR:return"f16";case VK_COMPONENT_TYPE_FLOAT32_KHR:return"f32";case VK_COMPONENT_TYPE_SINT8_KHR:return"s8";case VK_COMPONENT_TYPE_SINT32_KHR:return"s32";case VK_COMPONENT_TYPE_UINT8_KHR:return"u8";case VK_COMPONENT_TYPE_BFLOAT16_KHR:return"bf16";default:return"other";}}
int main(void){void*l=dlopen("libvulkan.so.1",RTLD_NOW);PFN_vkGetInstanceProcAddr g=dlsym(l,"vkGetInstanceProcAddr");
VkInstance i;VkApplicationInfo a={VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};
((PFN_vkCreateInstance)g(0,"vkCreateInstance"))(&(VkInstanceCreateInfo){VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&a},0,&i);
uint32_t n=4;VkPhysicalDevice p[4];((PFN_vkEnumeratePhysicalDevices)g(i,"vkEnumeratePhysicalDevices"))(i,&n,p);
PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR f=(void*)g(i,"vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
uint32_t c=0;f(p[0],&c,0);VkCooperativeMatrixPropertiesKHR pr[128];for(uint32_t k=0;k<c;k++)pr[k]=(VkCooperativeMatrixPropertiesKHR){VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR};
if(c>128)c=128;f(p[0],&c,pr);for(uint32_t k=0;k<c;k++)printf("M%u N%u K%u A=%s B=%s C=%s R=%s scope=%d\n",pr[k].MSize,pr[k].NSize,pr[k].KSize,ct(pr[k].AType),ct(pr[k].BType),ct(pr[k].CType),ct(pr[k].ResultType),pr[k].scope);}
