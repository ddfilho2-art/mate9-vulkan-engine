# Mate 9 Vulkan Engine

Projeto de bring-up de um runtime Vulkan alternativo para o **Huawei Mate 9 MHA-AL00**, com foco inicial na Mali-G71 do Kirin 960 e em execução isolada, sem root e sem substituir o driver gráfico do sistema.

> **Estado em 01/01/2027:** o PanVK carregou no processo do APK do Mate 9 e passou testes reais de Vulkan, incluindo importação AHardwareBuffer, leitura de pixels produzidos pela GPU e 12/12 ciclos de exportação DMA-BUF próprios no R7. Isso valida o caminho de memória testado, mas **não** comprova ainda uma VkSwapchainKHR, apresentação Vulkan real, compatibilidade com Winlator/DXVK ou jogos. O R8 adiciona uma auditoria de viabilidade WSI no próprio ICD. O firmware e o driver gráfico de fábrica permanecem intocados.

## Objetivo

Validar, em etapas reproduzíveis, se o driver Mesa PanVK sobre a interface proprietária `mali_kbase` do Android pode funcionar na Mali-G71 do Mate 9. Em caso positivo, integrar o driver a um runtime próprio para Vulkan e, posteriormente, testar camadas de compatibilidade para jogos.

O objetivo não é apenas exibir dados do aparelho. A instrumentação é a primeira etapa para produzir um runtime gráfico funcional.

## Plataforma-alvo

| Item | Alvo conhecido / hipótese |
|---|---|
| Aparelho | Huawei Mate 9, variante MHA-AL00 |
| SoC | HiSilicon Kirin 960 |
| GPU | ARM Mali-G71 MP8 |
| Arquitetura Mesa | Bifrost v6 / PanVK JM |
| Sistema | Android 9 / API 28, EMUI 9.1 |
| ABI | arm64-v8a |
| Interface do kernel esperada | `mali_kbase`, dispositivo `/dev/mali0` |
| Root | Não pretendido |

As informações acima são referências públicas e precisam ser confirmadas no aparelho. Em particular, o kernel, a revisão do driver, o identificador real da GPU, a versão da UAPI Kbase e as permissões do nó de dispositivo não serão presumidos.

## Estratégia técnica

1. **Identificar o aparelho real:** coletar build, kernel, ABI, GPU/EGL, recursos Vulkan, módulo Kbase e permissões do `/dev/mali0`.
2. **Provar acesso pelo processo de aplicativo:** a permissão do usuário `shell` no ADB não prova que um APK comum possa abrir o dispositivo.
3. **Identificar a variante Kbase:** obter GPU ID, revisão, frontend (JM), UAPI e limites de memória/coerência sem alterar o kernel.
4. **Compilar e carregar PanVK isoladamente:** primeiro um teste de criação de instância/dispositivo e renderização offscreen; depois Android WSI/swapchain.
5. **Validar estabilidade e desempenho:** testes curtos, logs, integridade visual, consumo de memória e temperatura.
6. **Integrar runtime de jogos:** somente depois de Vulkan básico estar estável; investigar DXVK/Wine/FEX separadamente.

## Bases de código em avaliação

- [JimVulkan/mali-panvk](https://github.com/JimVulkan/mali-panvk): port de Mesa PanVK para Kbase; a matriz declara Bifrost v6 incluindo G71, mas os aparelhos testados listados são G76, G72 e G52 — G71 não está validada.
- [zenithblue-oss/panvk-kbase-android](https://github.com/zenithblue-oss/panvk-kbase-android): infraestrutura mais ampla para builds Android, perfis Kbase, testes e PanPlay/PanProbe. Seu PanPlay declara `minSdk 28`; o PanProbe atual declara `minSdk 29`.
- [Documentação oficial Mesa/Panfrost](https://docs.mesa3d.org/drivers/panfrost.html): identifica G71/G72 como Bifrost v6 e descreve PanVK para essa família.

Nenhum desses projetos será copiado integralmente sem análise de licença, dependências, API mínima e compatibilidade com o Kbase específico do Mate 9.

## Primeira atividade no aparelho

**O caminho principal é instalar o APK, sem ADB e sem terminal:**

1. Na aba Actions deste repositório, abra a execução mais recente e bem-sucedida de `Build Mate 9 diagnostic APK`.
2. Baixe o artefato `mate9-vulkan-diagnostics-apk` e extraia `app-debug.apk`.
3. Transfira o APK ao Mate 9, abra-o no gerenciador de arquivos ou baixe-o diretamente no telefone.
4. Autorize a instalação dessa fonte quando o Android solicitar.
5. Abra `Mate 9 Vulkan Diagnostics` e toque em `Executar bateria de testes`.
6. O relatório deverá incluir acesso ao Kbase pelo UID do APK, negociação JM e propriedades brutas da GPU. Salve o TXT em Downloads e anexe-o nesta conversa.

O APK usa minSdk/targetSdk 28, não pede permissões especiais e não precisa de ADB, Termux ou outro aplicativo de terminal. A consulta Kbase utiliza apenas os ioctls documentados de negociação e propriedades; não submete jobs à GPU.

Quando tivermos um driver PanVK Android/Bionic validado para importação, o botão `Importar driver PanVK (.so ou ZIP)` permitirá carregá-lo no teste isolado. A bancada então executará compute e renderização offscreen, sem jogos ou emuladores.

O script PowerShell em `scripts/collect-mate9-diagnostics.ps1` permanece como alternativa complementar via ADB, mas não é obrigatório.

## Estrutura

- `scripts/`: coleta e validação no host.
- `diagnostics/`: instruções e relatórios locais (saídas não são versionadas).
- `docs/`: arquitetura, decisões técnicas e critérios de aceite.
- `android-app/`: APK de diagnóstico para Android 9, com teste de acesso ao Kbase pelo UID do aplicativo.
- `runtime/`: integração do driver e runtime de jogos, após os gates de compatibilidade.

## Regras de segurança do projeto

- Não exigir root, desbloqueio do bootloader, flash, kernel customizado ou alteração de SELinux.
- Nunca substituir ou renomear bibliotecas Vulkan/EGL do sistema.
- Nunca executar testes de escrita no dispositivo Kbase; a validação começa com abertura e ioctls de consulta definidos na UAPI.
- Não ativar o PanVK como driver global. O carregamento será restrito ao processo do runtime próprio.
- Toda build deve registrar commit-fonte, toolchain, API NDK, hashes e logs de teste.
- Um crash deve gerar relatório recuperável; testes de carga só serão feitos depois dos testes curtos.

## Testes independentes do motor

A bancada nativa inclui consulta da UAPI JM e propriedades do Kbase pelo UID do APK, importação com validação ELF64/AArch64 e SHA-256, carregamento direto do PanVK ICD, enumeração Vulkan, memória, compute SPIR-V com leitura exata (`0x12345678`) e renderização de triângulo offscreen 32×32 com comparação de pixels. A próxima fase é Android Surface/Swapchain, resize/recreate e estabilidade repetida. Nenhum jogo ou emulador é necessário para as provas do driver. Ver [docs/SELF_TEST_SUITE.md](docs/SELF_TEST_SUITE.md).

## Estado atual

Ver [docs/IMPLEMENTATION_PLAN.md](docs/IMPLEMENTATION_PLAN.md), [docs/TECHNICAL_BASELINE.md](docs/TECHNICAL_BASELINE.md) e [docs/SELF_TEST_SUITE.md](docs/SELF_TEST_SUITE.md). A etapa manual será instalar o APK, importar o PanVK `.so` quando a build compatível estiver pronta e enviar o TXT gerado no telefone.
