# Mate 9 Vulkan Engine — R11: renderização gráfica direta na swapchain

## Base e escopo

- Branch: `bringup/mate9-r11-swapchain-graphics`
- Base funcional: R10 Android WSI / swapchain / present.
- Dispositivo-alvo: Huawei Mate 9 MHA-AL00, Hi3660/Kirin 960, Mali-G71 MP8, Android 9/API 28, kernel 4.9.148.
- Execução: UID normal do aplicativo, sem root e sem trocar o driver Vulkan global do Android.
- Não alterar nem incorporar o projeto Mate 9 Performance Engine.

## Evidência anterior

- R7: DMA-BUF / AHardwareBuffer, importação, binding, acesso GPU e readback.
- R8/R9: Android WSI extensions, superfície e backend AHardwareBuffer.
- R10: `VkSwapchainKHR` criada; 500/500 imagens adquiridas, submetidas e apresentadas; usuário confirmou visualmente as cinco cores no painel.
- A bateria PanVK já havia criado uma pipeline gráfica offscreen com os shaders atuais, desenhado um triângulo via `vkCmdDraw` e validado os pixels centrais e de fundo por readback.

R11 evita alterar os shaders nesta etapa. Reutiliza o vertex e fragment SPIR-V já compilados pelo CMake, isolando a variável nova: renderizar diretamente nas imagens da swapchain.

## Objetivo

Trocar o caminho de transferência/limpeza do R10 por um caminho gráfico Vulkan real:

1. Criar swapchain com `VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT`, anunciado pela surface e suportado pelo backend Android AHB do PanVK.
2. Criar uma `VkImageView` para cada imagem da swapchain.
3. Criar um `VkRenderPass` com formato RGBA8, clear + store e layout final `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR`.
4. Criar uma framebuffer por imagem.
5. Criar módulos de shader a partir de `mate9_offscreen_vert_spv` e `mate9_offscreen_frag_spv`.
6. Criar `VkPipelineLayout` e `VkGraphicsPipeline` com triangle-list, sem vertex buffers (usa `gl_VertexIndex`).
7. Para cada imagem adquirida, iniciar render pass, limpar o fundo em azul-marinho, bindar a pipeline, executar `vkCmdDraw(3, 1, 0, 0)` e encerrar o render pass.
8. Submeter o command buffer, aguardar fence e apresentar por `vkQueuePresentKHR`.
9. Repetir nos checkpoints 1, 10, 100 e 500 quadros.

## Renderização esperada

- Fundo azul-marinho escuro, gerado pelo clear do render pass.
- Triângulo verde luminoso, gerado pelo fragment shader.
- O triângulo é produzido na GPU diretamente na imagem adquirida da swapchain.
- O backend R9 continua fazendo a ponte experimental AHardwareBuffer → cópia CPU → ANativeWindow. R11 não é zero-copy e não é benchmark de FPS.

## Instrumentação e critérios

O relatório deve separar:
- criação do render pass;
- quantidade de image views e framebuffers;
- criação dos módulos SPIR-V;
- criação da pipeline gráfica;
- imagens adquiridas;
- chamadas de draw;
- submissões/fences;
- chamadas de present e SUCCESS/SUBOPTIMAL/falhas;
- checkpoints de 1/10/100/500.

**R11 básico aprovado:** pipeline e render pass criados, framebuffers associados às imagens da swapchain, `vkCmdDraw` executado, submissão concluída e present aceito.

**R11 visual aprovado:** triângulo verde visível sobre o fundo azul-marinho no painel do Mate 9.

**R11 estabilidade aprovado:** execução até 500 quadros sem falhas, deadlock ou crash.

A confirmação visual é necessária porque o backend de apresentação é experimental. O código não declara sucesso visual apenas com base no retorno de `vkQueuePresentKHR`.

## Limitações deliberadas

- Nesta etapa não há textura, sampler ou descriptor set; primeiro queremos provar o caminho de geometria + shaders + render pass.
- Não há readback das imagens da swapchain: as surface capabilities observadas oferecem `COLOR_ATTACHMENT` e `TRANSFER_DST`, mas não `TRANSFER_SRC`. A imagem final é validada visualmente; o teste offscreen anterior continua sendo a referência para readback numérico de shader/pixels.
- Sincronização permanece serial/conservadora, sem semáforos de acquire/present. Otimizar após validar a renderização direta.
- O sucesso do build Android não equivale à aprovação no dispositivo. O R11 só será considerado confirmado depois do relatório executado no Mate 9 e da inspeção visual.

## Identidade do aplicativo

Pacote isolado: `com.ddfilho2.mate9vulkan.surfaceprobe.r11graphics`. Mantém R7/R8 e R10 instaláveis em paralelo para comparação.
