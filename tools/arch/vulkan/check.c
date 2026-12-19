/* User-invoked end-to-end checks for the Arch guest. Verify GPU results,
   including reads from the Metal-visible aperture, not just device names. */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <EGL/egl.h>
#include <vulkan/vulkan.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "check-spv.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Failed at %s\n", #expr); return false; } } while (0)
#define VK(expr) do { VkResult r = (expr); if (r != VK_SUCCESS) { \
    fprintf(stderr, "Vulkan error %d at %s\n", r, #expr); return false; } } while (0)

static bool compute(void) {
    VkApplicationInfo app = {.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName="Henge GPU check",.apiVersion=VK_API_VERSION_1_1};
    VkInstanceCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
    VkInstance instance;
    VK(vkCreateInstance(&ci, NULL, &instance));
    VkPhysicalDevice physical;
    uint32_t count = 1;
    VkResult r = vkEnumeratePhysicalDevices(instance, &count, &physical);
    CHECK(count && (r == VK_SUCCESS || r == VK_INCOMPLETE));
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical, &props);
    printf("Vulkan %u.%u     %s\n", VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), props.deviceName);
    CHECK(strstr(props.deviceName, "Henge Metal"));
    float priority = 1.f;
    VkDeviceQueueCreateInfo queue_info = {.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount=1, .pQueuePriorities=&priority};
    VkDeviceCreateInfo device_info = {.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount=1, .pQueueCreateInfos=&queue_info};
    VkDevice device;
    VK(vkCreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, 0, 0, &queue);
    CHECK(queue);

    enum { N = 4096, BYTES = N * sizeof(uint32_t) };
    VkBufferCreateInfo buffer_info = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size=BYTES,
        .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;
    VK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements req;
    VkPhysicalDeviceMemoryProperties types;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    vkGetPhysicalDeviceMemoryProperties(physical, &types);
    uint32_t flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = 0;
    while (type < types.memoryTypeCount && (!(req.memoryTypeBits & (1u << type)) ||
           (types.memoryTypes[type].propertyFlags & flags) != flags)) type++;
    CHECK(type < types.memoryTypeCount);
    VkMemoryAllocateInfo alloc = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=req.size,.memoryTypeIndex=type};
    VkDeviceMemory memory;
    VK(vkAllocateMemory(device, &alloc, NULL, &memory));
    VK(vkBindBufferMemory(device, buffer, memory, 0));
    void *mapped;
    VK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    uint32_t *values = mapped;
    for (uint32_t i = 0; i < N; ++i) values[i] = i * 7;

    VkDescriptorSetLayoutBinding binding = {.descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount=1, .stageFlags=VK_SHADER_STAGE_COMPUTE_BIT};
    VkDescriptorSetLayoutCreateInfo sl = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount=1, .pBindings=&binding};
    VkDescriptorSetLayout set_layout;
    VK(vkCreateDescriptorSetLayout(device, &sl, NULL, &set_layout));
    VkDescriptorPoolSize size = {.type=binding.descriptorType,.descriptorCount=1};
    VkDescriptorPoolCreateInfo pool_info = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets=1,.poolSizeCount=1,.pPoolSizes=&size};
    VkDescriptorPool pool;
    VK(vkCreateDescriptorPool(device, &pool_info, NULL, &pool));
    VkDescriptorSetAllocateInfo sa = {.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool=pool,.descriptorSetCount=1,.pSetLayouts=&set_layout};
    VkDescriptorSet set;
    VK(vkAllocateDescriptorSets(device, &sa, &set));
    VkDescriptorBufferInfo range = {.buffer=buffer,.range=BYTES};
    VkWriteDescriptorSet write = {.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstSet=set,
        .descriptorType=binding.descriptorType, .descriptorCount=1, .pBufferInfo=&range};
    vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
    VkPipelineLayoutCreateInfo layout_info = {.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount=1,.pSetLayouts=&set_layout};
    VkPipelineLayout layout;
    VK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
    VkShaderModuleCreateInfo shader_info = {.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize=sizeof check_shader,.pCode=check_shader};
    VkShaderModule module;
    VK(vkCreateShaderModule(device, &shader_info, NULL, &module));
    VkComputePipelineCreateInfo pc = {.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=module,.pName="main"},.layout=layout};
    VkPipeline pipe;
    VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pc, NULL, &pipe));

    VkCommandPoolCreateInfo cp = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool commands;
    VK(vkCreateCommandPool(device, &cp, NULL, &commands));
    VkCommandBufferAllocateInfo ca = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool=commands,.commandBufferCount=1,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(device, &ca, &cmd));
    VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VK(vkBeginCommandBuffer(cmd, &begin));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    vkCmdDispatch(cmd, N/64, 1, 1);
    VkMemoryBarrier read = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &read, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount=1, .pCommandBuffers=&cmd};
    VkFenceCreateInfo fi = {.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(device, &fi, NULL, &fence));
    VK(vkQueueSubmit(queue, 1, &submit, fence));
    VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(10000000000)));
    for (uint32_t i = 0; i < N; ++i) CHECK(values[i] == 36 * i + 19);
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, commands, NULL);
    vkDestroyPipeline(device, pipe, NULL);
    vkDestroyShaderModule(device, module, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyDescriptorSetLayout(device, set_layout, NULL);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    printf("  PASS  Compute shader verified %u results\n\n", N);
    return true;
}

static bool es_compute(void) {
    const GLchar *src =
        "#version 310 es\n"
        "layout(local_size_x=32) in;\n"
        "layout(std430, binding=0) buffer Results { uint values[]; };\n"
        "void main(){ uint i=gl_GlobalInvocationID.x; values[i]=i*i+17u; }";
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    GLint success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    CHECK(success);
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glDeleteShader(shader);
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &success);
    CHECK(success);
    glUseProgram(program);
    enum { N = 1024, SIZE = N * sizeof(GLuint) };
    GLuint buffer;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
    glBufferData(GL_SHADER_STORAGE_BUFFER, SIZE, NULL, GL_DYNAMIC_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffer);
    glDispatchCompute(N / 32, 1, 1);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    const GLuint *result = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, SIZE, GL_MAP_READ_BIT);
    CHECK(result);
    for (GLuint i = 0; i < N; ++i) CHECK(result[i] == i * i + 17u);
    CHECK(glUnmapBuffer(GL_SHADER_STORAGE_BUFFER));
    glDeleteBuffers(1, &buffer);
    glUseProgram(0);
    glDeleteProgram(program);
    CHECK(glGetError() == GL_NO_ERROR);
    printf("  PASS  Compute shader verified %u results\n", N);
    return true;
}

static bool link_draw(GLuint *out, const char *prefix, const char *vert, const char *frag, bool capture) {
    GLuint program = glCreateProgram();
    const char *source[] = {vert, frag};
    for (int i = 0; i < 2; ++i) {
        GLuint shader = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char *parts[] = {prefix, source[i]};
        glShaderSource(shader, 2, parts, NULL);
        glCompileShader(shader);
        GLint compiled;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        CHECK(compiled);
        glAttachShader(program, shader);
        glDeleteShader(shader);
    }
    glBindAttribLocation(program, 0, "pos");
    const char *varying = "capture";
    if (capture) glTransformFeedbackVaryings(program, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint linked;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    glUseProgram(program);
    *out = program;
    return true;
}

/* A WebGL-style gradient. The variable loop bound keeps the compiler
   from flattening the branches into a single select. That would hide
   the split component loads that tripped Metal in Firefox. */
static bool varying_test(const char *prefix) {
    GLuint program;
    CHECK(link_draw(&program, prefix,
        "in vec2 pos; flat out vec4 stops; void main(){"
        "  stops=vec4(0.0,8.0,16.0,24.0)+float(gl_InstanceID);"
        "  gl_Position=vec4(pos,0.0,1.0); }",
        "flat in vec4 stops; out vec4 color; void main(){"
        "  float x=gl_FragCoord.x; float f;"
        "  if (x<stops.y) {"
        "    f=0.0; for (int i=0;i<int(stops.y);i++) f+=(x-stops.x)/64.0;"
        "  }"
        "  else if (x<stops.z) f=1.0;"
        "  else f=clamp((stops.w-x)/(stops.w-stops.z),0.0,1.0);"
        "  color=vec4(f,1.0-f,0.0,1.0); }", false));
    const GLfloat screen[] = {-1,-1, 3,-1, -1,3};
    glBufferData(GL_ARRAY_BUFFER, sizeof screen, screen, GL_STATIC_DRAW);
    glDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1);
    GLubyte row[32][4];
    glReadPixels(0, 16, 32, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
    CHECK(glGetError() == GL_NO_ERROR);
    for (int x = 0; x < 32; ++x) {
        /* Pixel centers cross an 8-pixel ramp, plateau and falling ramp.
           Use sixteenths and allow one UNORM rounding step. */
        int red = x < 8 ? 2*x + 1 : x < 16 ? 16 : x < 24 ? 47 - 2*x : 0;
        CHECK(abs(row[x][0] * 16 - 255*red) <= 16 && abs(row[x][1] * 16 - 255*(16-red)) <= 16 &&
              row[x][2] == 0 && row[x][3] == 255);
    }
    glUseProgram(0);
    glDeleteProgram(program);
    printf("  PASS  Packed varying gradient verified\n");
    return true;
}

static bool draw(bool es) {
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(display != EGL_NO_DISPLAY && eglInitialize(display, NULL, NULL));
    CHECK(eglBindAPI(es ? EGL_OPENGL_ES_API : EGL_OPENGL_API));
    const EGLint attr[] = {EGL_RENDERABLE_TYPE, es ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT,
                           EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLConfig cfg;
    EGLint count = 0;
    CHECK(eglChooseConfig(display, attr, &cfg, 1, &count) && count == 1);
    const EGLint es_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(display, cfg, EGL_NO_CONTEXT, es ? es_attr : NULL);
    CHECK(ctx != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *version = (const char *)glGetString(GL_VERSION);
    CHECK(renderer && version);
    printf("%s%s\n  %s\n", es ? "" : "OpenGL ", version, renderer);
    CHECK(strstr(renderer, "Henge Metal") && strstr(renderer, "zink"));
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    CHECK(major > 3 || (major == 3 && minor >= 1));
    GLuint texture, fb, vb;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, 32, 32);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    const char *prefix = es ? "#version 310 es\nprecision highp float;\n" : "#version 140\n";
    GLuint program;
    CHECK(link_draw(&program, prefix,
        "in vec2 pos; out vec2 capture; void main(){ capture=2.0*pos; gl_Position=vec4(pos,0.0,1.0); }",
        "out vec4 color; void main(){ color=vec4(0.0,1.0,0.0,1.0); }", true));
    const GLfloat triangle[] = {-1,-1, 1,-1, 0,1};
    glGenBuffers(1, &vb);
    glBindBuffer(GL_ARRAY_BUFFER, vb);
    glBufferData(GL_ARRAY_BUFFER, sizeof triangle, triangle, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    GLuint output, query;
    glGenBuffers(1, &output);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, output);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof triangle, NULL, GL_DYNAMIC_COPY);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, output);
    glGenQueries(1, &query);
    glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, query);
    glBeginTransformFeedback(GL_TRIANGLES);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glEndTransformFeedback();
    glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    GLuint primitives = 0;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
    CHECK(primitives == 1);
    float *vertices = glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, sizeof triangle, GL_MAP_READ_BIT);
    CHECK(vertices);
    for (unsigned i = 0; i < sizeof triangle / sizeof *triangle; ++i) CHECK(vertices[i] == 2 * triangle[i]);
    CHECK(glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER));
    glDeleteQueries(1, &query);
    glDeleteBuffers(1, &output);
    GLubyte pixels[32][32][4];
    glReadPixels(0, 0, 32, 32, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    CHECK(glGetError() == GL_NO_ERROR);
    unsigned verified = 0;
    for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) {
        int edge = 32 - y - abs(2*x - 31);
        if (abs(edge) <= 1) continue;
        GLubyte *rgba = pixels[y][x];
        CHECK(!rgba[0] && rgba[1] == (edge > 0 ? 255 : 0) &&
              rgba[2] == (edge > 0 ? 0 : 255) && rgba[3] == 255);
        verified++;
    }
    glUseProgram(0);
    glDeleteProgram(program);
    CHECK(varying_test(prefix));
    glDeleteBuffers(1, &vb);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &texture);
    if (es) CHECK(es_compute());
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, ctx);
    eglTerminate(display);
    printf("  PASS  Vertex capture and %u rendered pixels verified\n\n", verified);
    return true;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2 || strcmp(argv[1], "--check")) {
        puts("henge-gpu --check   Run Vulkan compute, desktop OpenGL and OpenGL ES tests.\n"
             "vkcube --wsi wayland   Show the Vulkan demo.\n"
             "es2gears_wayland   Show the OpenGL ES demo.\n"
             "henge-software COMMAND   Use software rendering for an OpenGL app.");
        return argc == 1 || (argc == 2 && !strcmp(argv[1], "--help")) ? 0 : 2;
    }
    bool vk = compute(), gl = draw(false), gles = draw(true);
    if (vk && gl && gles) {
        puts("All three graphics checks passed on Metal.");
        puts("Experimental driver. Some line, border and logic operations are limited.");
        puts("For incompatible OpenGL apps, run henge-software followed by the command.");
        return 0;
    }
    fprintf(stderr, "Check failed. Run inside the Henge Wayland desktop with GPU acceleration enabled.\n");
    return 1;
}
