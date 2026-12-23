#!/usr/bin/env python3
"""Build both halves of Henge's arm64 Vulkan transport from one pinned registry.

The two platforms have the same object layout. A packet is a preorder stream
of structures and arrays, aligned to eight bytes. No sender-provided offset,
native address, callback or procedure name is used to dispatch on the host.
Only the commands and extension structures listed here can cross the device.
"""
import hashlib
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

xml = Path(sys.argv[1]).read_bytes()
if hashlib.sha256(xml).hexdigest() != '264d0d7350e37d70c82407fb430d085040fc01a9a961d43dec8c2d6ed1dfd183':
    raise ValueError("Expected Vulkan-Headers v1.4.357 vk.xml")
root = ET.fromstring(xml)
directory = Path(sys.argv[2])
directory.mkdir(exist_ok=True, parents=True)


def api(node):
    return 'vulkan' in node.get('api', 'vulkan').split(',')


def decl(m):
    return (m.text or '') + m.findtext('type') + (m.find('type').tail or '') + m.findtext('name') + (m.find('name').tail or '').strip()


def names(text):
    return set(text.split())


# WSI, pointer lifetimes, and descriptor update templates live in the ICD.
# In particular, dma-buf/fd, host import, Metal objects and Apple surfaces
# are deliberately absent from the exposed extension set.
extensions = names("""
KHR_16bit_storage KHR_8bit_storage KHR_bind_memory2 KHR_copy_commands2
KHR_create_renderpass2 KHR_dedicated_allocation KHR_depth_stencil_resolve
KHR_descriptor_update_template KHR_device_group KHR_driver_properties KHR_dynamic_rendering
KHR_external_fence KHR_external_memory KHR_external_semaphore
KHR_format_feature_flags2 KHR_get_memory_requirements2 KHR_image_format_list
KHR_imageless_framebuffer KHR_index_type_uint8 KHR_load_store_op_none
KHR_maintenance1 KHR_maintenance2 KHR_maintenance3 KHR_maintenance4
KHR_maintenance5 KHR_map_memory2 KHR_multiview KHR_portability_subset
KHR_relaxed_block_layout KHR_robustness2 KHR_sampler_mirror_clamp_to_edge
KHR_sampler_ycbcr_conversion KHR_separate_depth_stencil_layouts
KHR_shader_draw_parameters KHR_shader_float_controls KHR_shader_float16_int8
KHR_shader_integer_dot_product KHR_shader_non_semantic_info
KHR_shader_subgroup_extended_types KHR_shader_terminate_invocation KHR_spirv_1_4
KHR_storage_buffer_storage_class KHR_swapchain_mutable_format KHR_synchronization2
KHR_timeline_semaphore KHR_uniform_buffer_standard_layout KHR_variable_pointers
KHR_vertex_attribute_divisor KHR_vulkan_memory_model KHR_zero_initialize_workgroup_memory
EXT_4444_formats EXT_depth_clip_control EXT_descriptor_indexing
EXT_extended_dynamic_state EXT_host_query_reset
EXT_image_robustness EXT_index_type_uint8 EXT_load_store_op_none EXT_memory_budget
EXT_pipeline_creation_cache_control EXT_robustness2 EXT_scalar_block_layout
EXT_separate_stencil_usage EXT_shader_demote_to_helper_invocation
EXT_shader_viewport_index_layer EXT_subgroup_size_control EXT_texel_buffer_alignment
EXT_vertex_attribute_divisor
""")
instance_ext = names("""
KHR_get_physical_device_properties2 KHR_external_fence_capabilities
KHR_external_memory_capabilities KHR_external_semaphore_capabilities
KHR_device_group_creation
""")
local = names("""
GetInstanceProcAddr GetDeviceProcAddr EnumerateInstanceVersion
EnumerateInstanceExtensionProperties EnumerateInstanceLayerProperties
CreateInstance DestroyInstance EnumeratePhysicalDevices EnumeratePhysicalDeviceGroups
EnumerateDeviceLayerProperties EnumerateDeviceExtensionProperties
CreateDescriptorUpdateTemplate DestroyDescriptorUpdateTemplate UpdateDescriptorSetWithTemplate
GetPrivateData SetPrivateData CreatePrivateDataSlot DestroyPrivateDataSlot
GetPhysicalDeviceToolProperties GetBufferDeviceAddress GetBufferOpaqueCaptureAddress
GetDeviceMemoryOpaqueCaptureAddress GetDeviceGroupPeerMemoryFeatures
QueueBindSparse WaitForFences WaitSemaphores MapMemory MapMemory2 UnmapMemory2
""")
# Raw versions are private to the guest. They are wrapped for timeout handling,
# handle mapping or other extra work before they appear in the procedure table.
wrapped = names("""
WaitForFences WaitSemaphores EnumerateDeviceExtensionProperties MapMemory
""")
wsi = names("""
CreateWaylandSurfaceKHR GetPhysicalDeviceWaylandPresentationSupportKHR
CreateXcbSurfaceKHR GetPhysicalDeviceXcbPresentationSupportKHR
CreateXlibSurfaceKHR GetPhysicalDeviceXlibPresentationSupportKHR
DestroySurfaceKHR GetPhysicalDeviceSurfaceSupportKHR GetPhysicalDeviceSurfaceCapabilitiesKHR
GetPhysicalDeviceSurfaceFormatsKHR GetPhysicalDeviceSurfacePresentModesKHR
GetPhysicalDeviceSurfaceCapabilities2KHR GetPhysicalDeviceSurfaceFormats2KHR
CreateSwapchainKHR DestroySwapchainKHR GetSwapchainImagesKHR AcquireNextImageKHR
AcquireNextImage2KHR QueuePresentKHR GetDeviceGroupPresentCapabilitiesKHR
GetDeviceGroupSurfacePresentModesKHR GetPhysicalDevicePresentRectanglesKHR
""")
# Handwritten adapters run in the native process after decoding. The normal
# allocator and mapping entrypoints never accept guest pointers.
native = names("""
CreateDevice CreateImage AllocateMemory GetPhysicalDeviceProperties GetPhysicalDeviceProperties2
GetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties2
GetPhysicalDeviceFeatures GetPhysicalDeviceFeatures2
GetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties2
GetPhysicalDeviceExternalBufferProperties GetPhysicalDeviceExternalFenceProperties
GetPhysicalDeviceExternalSemaphoreProperties GetPhysicalDeviceImageFormatProperties2
GetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties2 GetPhysicalDeviceImageFormatProperties
EnumerateDeviceExtensionProperties WaitForFences WaitSemaphores
GetPipelineCacheData CreatePipelineCache DestroyDevice DestroyDescriptorSetLayout MapMemory
""")
types = {e.get('name') or e.findtext('name'): e for e in root.findall('types/type') if api(e)}
commands = {e.get('name') or e.findtext('proto/name')[2:]: e
            for e in root.findall('commands/command') if api(e) and not e.get('alias')}
features = [e for e in root.findall('feature') if api(e) and e.get('number') <= '1.3']
features += [e for e in root.findall('extensions/extension') if e.get('name')[3:] in extensions | instance_ext]
wanted = {p.get('name')[2:] for f in features for r in f.findall('require') if api(r)
          for p in r.findall('command') if api(p)}
exposed = {p.get('name') for f in features for r in f.findall('require') if api(r)
           for p in r.findall('type') if api(p)}
# Extensions promoted after our API version name aliases of core structs.
# Include their canonical definitions so pNext feature queries survive.
while True:
    canonical = {types[k].get('alias') for k in exposed if k in types and types[k].get('alias')}
    if canonical <= exposed:
        break
    exposed |= canonical
aliases = {e.get('name')[2:]:e.get('alias')[2:] for e in root.findall('commands/command')
           if api(e) and e.get('alias') and e.get('name')[2:] in wanted}
wire = sorted(({aliases.get(n,n) for n in wanted} - local - wsi | wrapped) - {'CmdPushDescriptorSetWithTemplate'})
handles = sorted(n for n, t in types.items() if t.get('category') == 'handle' and not t.get('alias'))
dispatch = names("VkInstance VkPhysicalDevice VkDevice VkQueue VkCommandBuffer")
def members(t):
    return [p for p in t.findall('member') if api(p)]
def params(c):
    return [p for p in commands[c].findall('param') if api(p)]
def n(m): return m.findtext('name')
def type_of(m):
    k=m.findtext('type')
    while k in types and types[k].get('alias'):
        k=types[k].get('alias')
    return k
def output(m):
    d=decl(m)
    return '*' in d and 'const ' not in d and type_of(m) != 'VkAllocationCallbacks'
def pointer(m):
    return '*' in decl(m) or '[' in decl(m)
def category(k):
    return types[k].get('category','') if k in types else ''
def stype(t):
    return next((m.get('values') for m in members(t) if n(m)=='sType'),None)
def extend(t):
    return set(t.get('structextends','').split(','))
def args(c):
    return ', '.join(decl(p) for p in params(c)) or 'void'
def result(c): return commands[c].findtext('proto/type')
def signature(c):
    return 'static '+result(c)+' VKAPI_CALL g'+c+'('+args(c)+')'
def write(name, lines):
    (directory/name).write_text('/* Generated by tools/arch/vulkan/generate.py. */\n'+'\n'.join(lines)+'\n')

# We allow pNext nodes only where their public definition permits them.
# Inline handles and nested pointers in a union would require a tagged codec.
skip_chain = names("""
VkPhysicalDeviceGroupProperties VkDeviceGroupDeviceCreateInfo
VkMemoryOpaqueCaptureAddressAllocateInfo VkBufferOpaqueCaptureAddressCreateInfo
VkBufferDeviceAddressCreateInfoEXT VkExportMemoryAllocateInfo
VkExportSemaphoreCreateInfo VkExportFenceCreateInfo VkDevicePrivateDataCreateInfo
VkMemoryMapPlacedInfoEXT VkCopyMemoryToImageInfo VkCopyImageToMemoryInfo
VkDeviceGroupSubmitInfo VkProtectedSubmitInfo VkDeviceGroupBindSparseInfo
VkBindBufferMemoryDeviceGroupInfo VkBindImageMemoryDeviceGroupInfo
VkDeviceGroupRenderPassBeginInfo VkDeviceGroupCommandBufferBeginInfo
VkImageSwapchainCreateInfoKHR VkBindImageMemorySwapchainInfoKHR
""")
chain = {k for k,t in types.items() if k in exposed and k not in skip_chain and t.get('structextends') and
         stype(t) and t.get('category')=='struct' and not t.get('alias')}
structures = set()
def visit(k):
    if k in structures or category(k)!='struct' or k=='VkAllocationCallbacks': return
    structures.add(k)
    for m in members(types[k]):
        visit(type_of(m))
for c in wire:
    for p in params(c): visit(type_of(p))
while True:
    before=len(structures)
    for k in chain:
        if extend(types[k]) & structures:
            visit(k)
    if len(structures)==before:break
chain=sorted(chain & structures)
def complex_type(k):
    return (k in handles or (k in structures and
           any('*' in decl(m) or complex_type(type_of(m)) for m in members(types[k]))))
walked=sorted(k for k in structures if complex_type(k))
if '--list' in sys.argv:
    print('wire',len(wire), 'structures',len(structures),'visitors',len(walked),'chain',len(chain))
    print("extra",set(wire)-{c for c in wire if c in commands and c in {p.get('name')[2:] for f in features if f.tag=='feature' for p in f.findall('require/command')}})
    print("lengths",set(m.get('altlen',m.get('len')) for k in walked for m in members(types[k]) if pointer(m) and not re.fullmatch(r'\w*',m.get('len',''))))
    for k in walked:
        for m in members(types[k]):
            if ('**' in decl(m) or 'const*' in decl(m) or ('[' in decl(m) and complex_type(type_of(m))) or
                    (pointer(m) and m.findtext('type')=='void' and n(m)!='pNext')):
                print(k, decl(m),m.get('len'))
    print('inconsistent',wanted - set(wire) - set(aliases) - local)
    print('local missing',local - commands.keys())
    print('unexpected', set(wire) & local - wrapped)
    print('output:',[c for c in wire if result(c) not in ('VkResult','void')])
    for c in wire:
        for p in params(c):
            if pointer(p) and (p.get('len') and re.search(r'\W',p.get('len')) or '[' in decl(p) or '**' in decl(p)):print(c,decl(p),p.get('len'))
    sys.exit(0)

used = {type_of(f) for c in wire for f in params(c)}
used |= {type_of(f) for k in walked for f in members(types[k])}
used |= dispatch
kinds = sorted(used & set(handles))

def structure_name(k):
    return stype(types[k]) or 'VK_STRUCTURE_TYPE_MAX_ENUM'

def arg_decl(m):
    if n(m)=='blendConstants': return 'const float *blendConstants'
    return decl(m)

proto = ['enum vk_op { OP_Open = 1, OP_Close, OP_Share,']
proto.extend('    OP_'+c+',' for c in wire)
proto.extend(['    OP_End', '};', 'enum vk_kind { K_None,'])
proto.extend('    K_'+k[2:]+',' for k in kinds)
proto.append('    K_Count\n};')
for c in wire:
    proto.append('struct req_'+c+' {')
    for f in params(c):
        proto.append('    '+arg_decl(f)+';')
    proto.append('};')
proto += ['static inline const char *op_name(unsigned op) {',
          '    switch (op) {']
proto += ['    case OP_'+c+': return "vk'+c+'";' for c in wire]
proto += ['    default: return "control";', '    }', '}']
proto += ['static inline bool cmd_async(unsigned op) {', '    switch (op) {']
proto.extend('    case OP_'+c+':' for c in wire if c.startswith('Cmd'))
proto += ['        return true;', '    default: return false;', '    }', '}']
write('vk-extensions.inc',['    "VK_'+e+'",' for e in sorted(extensions)])

def condition(k, field):
    if k=='VkWriteDescriptorSet':
        return {
            'pImageInfo':'uses_image(x->descriptorType)',
            'pBufferInfo':'uses_buffer(x->descriptorType)',
            'pTexelBufferView':'uses_view(x->descriptorType)'
        }.get(field)
    if k=='VkDescriptorSetLayoutBinding' and field=='pImmutableSamplers':
        return 'uses_sampler(x->descriptorType)'
    if k=='VkDescriptorImageInfo':
        return {'sampler':'uses_sampler(p->descriptor_type)',
                'imageView':'p->descriptor_type != VK_DESCRIPTOR_TYPE_SAMPLER'}.get(field)
    return None

def measure(k,m,fields):
    length=m.get('altlen') or m.get('len')
    if n(m)=='blendConstants': return '4'
    if length is None: return '1'
    if length=='null-terminated': return 'WIRE_STRING'
    if length.startswith('latexmath'): raise RuntimeError(decl(m))
    if length=='(rasterizationSamples + 31) / 32':
        return '((uint64_t)x->rasterizationSamples + 31) / 32'
    if length=='codeSize / 4':return 'x->codeSize / 4'
    value=length.split(',')[0].split('->')
    f=next(a for a in fields if n(a)==value[0])
    if len(value)>1:
        return '((const '+type_of(f)+' *)wire_ref(p, x->'+value[0]+'))->'+value[1]
    if pointer(f):
        return '*(const '+type_of(f)+' *)wire_ref(p, x->'+value[0]+')'
    return 'x->'+value[0]

def emit_field(k,m,fields,root_struct=False):
    key=n(m); t=type_of(m); field='x->'+key
    if not root_struct and '[' in decl(m):
        assert not complex_type(t)
        return []
    if key=='pNext':
        return ['    x->pNext = wire_chain(p, x->pNext, base, out);', '    if (p->failed) return;']
    if t=='VkAllocationCallbacks' or key in ('ppEnabledLayerNames','pInitialData'):
        return ['    '+field+' = NULL;']
    if key in ('enabledLayerCount','initialDataSize'):
        return ['    '+field+' = 0;']
    op=condition(k,key)
    lines=[]
    if op:
        lines.append('    if (!('+op+')) '+field+' = NULL;')
    if not pointer(m):
        if t in handles:
            lines.append('    '+field+' = ('+t+')wire_handle(p, K_'+t[2:]+', (uintptr_t)'+field+');')
            if root_struct and m is fields[0]:
                lines.append('    if (!'+field+') { invalid(p); return; }')
        elif t in walked:
            lines.append('    visit_'+t+'(p, &'+field+', '+structure_name(t)+', false);')
        return lines
    length=measure(k,m,fields)
    out = output(m) and (root_struct or k=='VkPipelineCreationFeedbackCreateInfo')
    required = (m.get('optional','').split(',')[0]!='true' or (out and not m.get('len')))
    if op: required=False
    if key in ('pViewports','pScissors','pResolveAttachments','pSampleMask','pColorAttachments',
               'pDepthStencilState','pColorBlendState','pVertexInputState','pDynamicState',
               'pImmutableSamplers','pVertexBindingDescriptions','pTessellationState'):
        required=False
    if key=='ppEnabledExtensionNames':
        return ['    x->ppEnabledExtensionNames = wire_names(p, x->ppEnabledExtensionNames, x->enabledExtensionCount);']
    if length=='WIRE_STRING':
        return ['    '+field+' = wire_string(p, '+field+', '+('true' if required else 'false')+');']
    if n(m)=='ppData':
        t='void *'
    item='uint8_t' if t=='void' else t
    kind='K_'+t[2:] if t in handles else 'K_None'
    if '->' in m.get('len','') or 'wire_ref' in length:
        lines.append('    if (p->failed) return;')
    lines += ['    {', '        uint64_t count = '+length+';',
              '        '+item+' *v = wire_array(p, '+field+', count, sizeof(*v), '+
              ('true' if required else 'false')+');',
              '        if (p->failed) return;']
    if out:
        lines.append('        if (v) wire_reply(p, '+field+', v, count, sizeof(*v), '+kind+', '+
                     ('sizeof(VkBaseOutStructure)' if t in walked and stype(types[t]) else '0')+');')
    if t in walked:
        if k=='VkWriteDescriptorSet' and key=='pImageInfo':
            lines.append('        p->descriptor_type = x->descriptorType;')
        lines += ['        for (size_t i = 0; v && i < count && !p->failed; i++)',
                  '            visit_'+t+'(p, v+i, '+structure_name(t)+', '+('true' if out else 'false')+');']
    elif t in handles and not out:
        lines += ['        for (size_t i = 0; v && i < count && !p->failed; i++)',
                  '            v[i] = ('+t+')wire_handle(p, '+kind+', (uintptr_t)v[i]);']
    lines += ['        '+field+' = wire_pointer(p, v);', '    }']
    return lines

codec=[]
for k in walked:
    codec += ['static void visit_'+k+'(Wire *, '+k+' *, VkStructureType, bool);']
codec += ['static void *wire_chain(Wire *p, const void *ptr, VkStructureType base, bool out) {',
          '    VkStructureType type;', '    while (wire_next(p, &ptr, &type)) {',
          '        switch (type) {']
for k in chain:
    t=types[k]
    parents=sorted({structure_name(a) for a in extend(t) & structures})
    if not parents:continue
    codec += ['        case '+stype(t)+':', '            if ('+' || '.join('base == '+name for name in parents)+') {',
              '                '+k+' *v = wire_array(p, ptr, 1, sizeof(*v), true);',
              '                if (!v) return NULL;',
              '                if (out) wire_reply(p, ptr, v, 1, sizeof(*v), K_None, sizeof(VkBaseOutStructure));',
              '                visit_'+k+'(p, v, base, out);',
              '                return wire_pointer(p, v);', '            }', '            break;']
codec += ['        default: break;', '        }','        ptr = wire_skip(p, ptr);', '    }',
          '    return NULL;', '}']
for k in walked:
    ms=members(types[k])
    codec += ['static void visit_'+k+'(Wire *p, '+k+' *x, VkStructureType base, bool out) {',
              '    (void)base; (void)out;']
    if stype(types[k]):
        codec.append('    if (x->sType != '+structure_name(k)+') { invalid(p); return; }')
    if k=='VkShaderModuleCreateInfo':
        codec.append('    if (x->codeSize < 20 || (x->codeSize & 3)) { invalid(p); return; }')
    for m in ms:codec+=emit_field(k,m,ms)
    codec.append('}')
for c in wire:
    ps=params(c)
    codec.append('static void walk_'+c+'(Wire *p, struct req_'+c+' *x) {')
    for m in ps:codec+=emit_field(c,m,ps,True)
    codec.append('}')
write('vk-codec.inc',codec)
# Derive compatibility from the wire format, shared headers and pinned types.
# A change to a host-only adapter must not disable an installed guest.
layout = hashlib.sha256(xml)
for name in ('codec.h', 'protocol.h'):
    layout.update(Path(__file__).with_name(name).read_bytes())
layout.update('\n'.join(proto + codec).encode())
revision = layout.hexdigest()[:8]
write('vk-protocol.inc', ['#define HVK_REVISION 0x' + revision + 'u'] + proto)

# Only typed calls with a checked first dispatchable handle reach this switch.
host=['static VkResult invoke(Wire *p) {','    switch (p->op) {']
for c in wire:
    ps=params(c)
    host+=['    case OP_'+c+': {', '        struct req_'+c+' *x = wire_root(p, NULL, sizeof(*x));',
           '        if (x) walk_'+c+'(p, x);',
           '        if (p->failed || p->pos != p->size || !preflight(p)) return VK_ERROR_DEVICE_LOST;']
    call=('host_'+c+'(p, ' if c in native else 'vk'+c+'(')+', '.join('x->'+n(m) for m in ps)+')'
    if result(c)=='void':
        host+=['        '+call+';', '        return VK_SUCCESS;']
    else:
        host.append('        return '+call+';')
    host.append('    }')
host+=['    default: return VK_ERROR_DEVICE_LOST;','    }','}']
write('vk-host.inc',host)
write('vk-adapters.inc',['static '+result(c)+' host_'+c+'(Wire *p, '+args(c)+');' for c in sorted(native)])
guest=[]
for c in wire:
    ps=params(c)
    ret='return ' if result(c)=='VkResult' else '(void)'
    guest += [signature(c).replace(' g'+c+'(', ' raw_'+c+'(' if c in wrapped else ' g'+c+'(')+' {',
              '    struct req_'+c+' r = {'+', '.join(n(m) for m in ps)+'};',
              '    Wire *w = begin_call('+n(ps[0])+', OP_'+c+');',
              '    if (!w) return'+(' VK_ERROR_DEVICE_LOST' if result(c)=='VkResult' else '')+';',
              '    struct req_'+c+' *request = wire_root(w, &r, sizeof(r));',
              '    if (request) walk_'+c+'(w, request);',
              '    '+ret+'end_call(w);', '}']
write('vk-guest.inc',guest)
all_funcs=set(wire)|local|wsi
write('vk-local.inc',[signature(c)+';' for c in sorted(local|wsi)])
table=[]
for c in sorted(all_funcs|{a for a,v in aliases.items() if v in all_funcs}):
    impl=aliases.get(c,c)
    ps=params(impl)
    t=type_of(ps[0]) if ps else None
    scope=0 if c in names('GetInstanceProcAddr CreateInstance EnumerateInstanceVersion EnumerateInstanceLayerProperties EnumerateInstanceExtensionProperties') else (1 if t in ('VkPhysicalDevice','VkInstance') else 2)
    table.append('    {"vk'+c+'", (PFN_vkVoidFunction)g'+impl+', '+str(scope)+'},')
write('vk-table.inc',table)
