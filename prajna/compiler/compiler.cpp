#include "prajna/compiler/compiler.h"

#include <filesystem>
#include <fstream>

#include "boost/algorithm/string.hpp"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm-c/Target.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "prajna/assert.hpp"
#include "prajna/codegen/llvm_codegen.h"
#include "prajna/exception.hpp"
#include "prajna/jit/execution_engine.h"
#include "prajna/logger.hpp"
#include "prajna/lowering/lower.h"
#include "prajna/parser/parse.h"
#include "prajna/transform/transform.h"
#include "prajna/transform/utility.hpp"

namespace prajna {

namespace {

// 把已优化的 LLVM 模块克隆后编译成宿主汇编。克隆是为了不改动即将交给 JIT 的原模块。
std::string EmitHostAssembly(llvm::Module* llvm_module) {
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();
    LLVMInitializeNativeAsmParser();

    auto triple = llvm::Triple(llvm::sys::getDefaultTargetTriple());
    std::string error;
    auto* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target) {
        return {};
    }

    llvm::TargetOptions options;
    // 与 JIT 相同，按本机 CPU 出汇编。"native" 不是合法处理器名，会被忽略成通用指令。
    const auto cpu = llvm::sys::getHostCPUName().str();
    std::string features;
    for (const auto& feature : llvm::sys::getHostCPUFeatures()) {
        features += feature.getValue() ? '+' : '-';
        features += feature.getKey().str();
        features.push_back(',');
    }
    std::unique_ptr<llvm::TargetMachine> target_machine(
        target->createTargetMachine(triple, cpu, features, options, std::nullopt));
    if (!target_machine) {
        return {};
    }

    auto clone = llvm::CloneModule(*llvm_module);
    clone->setTargetTriple(triple);
    clone->setDataLayout(target_machine->createDataLayout());

    llvm::SmallString<0> buffer;
    llvm::raw_svector_ostream stream(buffer);
    llvm::legacy::PassManager pass_manager;
    if (target_machine->addPassesToEmitFile(pass_manager, stream, nullptr,
                                            llvm::CodeGenFileType::AssemblyFile)) {
        return {};
    }
    pass_manager.run(*clone);
    return std::string(stream.str());
}

}  // namespace

namespace {

inline std::shared_ptr<lowering::SymbolTable> CreateSymbolTableTree(
    std::shared_ptr<lowering::SymbolTable> root_symbol_table,
    std::string prajna_source_package_path) {
    auto source_file_path_string =
        std::filesystem::path(prajna_source_package_path).lexically_normal().string();
    std::vector<std::string> result;
    boost::split(result, source_file_path_string, boost::is_any_of("/"));
    result.back() = std::filesystem::path(result.back()).stem().string();
    auto symbol_table_tree = root_symbol_table;
    std::filesystem::path symbol_table_source_path;
    for (auto path_part : result) {
        // .prajna不增加名字空间,
        // https://en.cppreference.com/w/cpp/filesystem/path/stem, ".prajna"的stem仍然是".prajna"
        if (path_part == ".prajna") {
            continue;
        }

        symbol_table_source_path /= std::filesystem::path(path_part);
        if (symbol_table_tree->Has(path_part)) {
            auto tmp_symbol_table_tree =
                lowering::SymbolGet<lowering::SymbolTable>(symbol_table_tree->Get(path_part));
            if (tmp_symbol_table_tree) {
                symbol_table_tree = tmp_symbol_table_tree;
                continue;
            }
        }

        auto new_symbol_table = lowering::SymbolTable::Create(symbol_table_tree);
        symbol_table_tree->Set(new_symbol_table, path_part);
        new_symbol_table->directory_path = symbol_table_source_path;
        new_symbol_table->name = path_part;
        symbol_table_tree = new_symbol_table;
    }

    return symbol_table_tree;
}

}  // namespace

std::shared_ptr<Compiler> Compiler::Create(bool clean_types) {
    if (clean_types) {
        ir::global_context.Reset();
    }
    std::shared_ptr<Compiler> self(new Compiler);
    self->_symbol_table = lowering::SymbolTable::Create(nullptr);
    self->jit_engine = std::make_shared<jit::ExecutionEngine>();
    self->jit_engine->BindBuiltinFunction();
    return self;
}

void Compiler::CompileBuiltinSourceFiles(std::string builtin_sources_dir) {
    this->AddPackageDirectoryPath(builtin_sources_dir);
    this->CompileProgram(".prajna", false);
}

std::shared_ptr<ir::Module> Compiler::CompileCode(
    std::string code, std::shared_ptr<lowering::SymbolTable> symbol_table, std::string file_name,
    bool is_interpreter) {
    // interpreter模式时候, lowering会直接执行函数, 故这里开始就捕获异常
    jit_engine->CatchRuntimeError();

    this->logger = Logger::Create(code);
    auto ast = prajna::parser::parse(code, file_name, logger);
    PRAJNA_ASSERT(ast);
    auto ir_lowering_module =
        prajna::lowering::lower(ast, symbol_table, logger, shared_from_this(), is_interpreter);
    ir_lowering_module->Name(file_name);
    ir_lowering_module->Fullname(file_name);
    for (auto ir_sub_module : ir_lowering_module->modules) {
        if (ir_sub_module == nullptr) continue;
        std::string sub_module_name =
            ir_lowering_module->Name() + "_" + ir::TargetToString(ir_sub_module->target);
        ir_sub_module->Name(sub_module_name);
        ir_sub_module->Fullname(sub_module_name);
    }
    auto ir_ssa_module = prajna::transform::Transform(ir_lowering_module);
    auto ir_codegen_module = prajna::codegen::LlvmCodegen(ir_ssa_module);
    auto ir_llvm_optimize_module = prajna::codegen::LlvmPass(ir_codegen_module);

    jit_engine->AddIRModule(ir_llvm_optimize_module);

    return ir_lowering_module;
}

void Compiler::GenLlvm(std::shared_ptr<ir::Module> ir_module) {
    auto ir_ssa_module = prajna::transform::Transform(ir_module);
    auto ir_codegen_module = prajna::codegen::LlvmCodegen(ir_ssa_module);
    // 调用Value::Detach 解除循环引用
    auto ir_llvm_optimize_module = prajna::codegen::LlvmPass(ir_codegen_module);
#ifdef PRAJNA_ENABLE_LLVM_DUMP
    ir_module->llvm_module->dump();
#endif
    if (this->capture_assembly && ir_llvm_optimize_module->llvm_module) {
        this->captured_assembly = EmitHostAssembly(ir_llvm_optimize_module->llvm_module);
    }
    jit_engine->AddIRModule(ir_llvm_optimize_module);
}

void Compiler::ExecuteCodeInRelp(std::string script_code) {
    try {
        static int command_id = 0;

        auto ir_module = this->CompileCode(script_code, _symbol_table,
                                           ":cmd" + std::to_string(command_id++), true);
        if (!ir_module) return;

        // @note 会有一次输入多个句子的情况
        for (auto ir_function : ir_module->functions) {
            if (ir_function->annotation_dict.count("\\command")) {
                auto fun_fullname = ir_function->Fullname();
                auto fun_ptr = reinterpret_cast<void (*)(void)>(GetSymbolValue(fun_fullname));
                fun_ptr();
            }
        }
    } catch (CompileError error) {
        ///  编译器需要继续执行其他指令
    } catch (RuntimeError error) {
        /// 捕获runtime错误
    }
}

void Compiler::ExecuteProgram(std::filesystem::path program_path) {
    this->settings.print_result = false;
    bool is_script = program_path.extension() == ".prajnascript";
    auto ir_module = CompileProgram(program_path, is_script);
    if (is_script) {
        for (auto ir_function : ir_module->functions) {
            if (ir_function->annotation_dict.count("\\command")) {
                auto fun_fullname = ir_function->Fullname();
                auto fun_ptr = reinterpret_cast<void (*)(void)>(GetSymbolValue(fun_fullname));
                fun_ptr();
            }
        }
    } else {
        ExecutateMainFunction();
    }
}

void Compiler::ExecutateMainFunction() {
    std::set<std::shared_ptr<ir::Function>> main_functions;

    this->_symbol_table->Each([this, &main_functions](lowering::Symbol symbol) {
        if (auto ir_value = lowering::SymbolGet<ir::Value>(symbol)) {
            if (auto ir_function = Cast<ir::Function>(ir_value)) {
                if (ir_function->Name() == "Main") {
                    main_functions.insert(ir_function);
                    if (main_functions.size() >= 2) {
                        return;
                    }

                    auto function_pointer = GetSymbolValue(ir_function->Fullname());
                    jit_engine->CatchRuntimeError();
                    reinterpret_cast<void (*)(void)>(function_pointer)();
                }
            }
        }
    });

    if (main_functions.empty()) {
        logger->Error("the main function is not found");
    }

    if (main_functions.size() >= 2) {
        logger->Error("the main function is duplicate");
        for (auto ir_function : main_functions) {
            logger->Note(ir_function->source_location);
        }
    }
}

int64_t Compiler::GetSymbolValue(std::string symbol_name) {
    return this->jit_engine->GetValue(symbol_name);
}

void Compiler::AddPackageDirectoryPath(std::string package_directory) {
    if (!std::filesystem::is_directory(std::filesystem::path(package_directory))) {
        auto error_message = fmt::format("{} is not a valid package directory",
                                         fmt::styled(package_directory, fmt::fg(fmt::color::red)));
        fmt::print("{}", error_message);
        throw std::runtime_error(error_message);
    }
    package_directories.push_back(std::filesystem::path(package_directory));
}

void Compiler::RunTests(std::filesystem::path prajna_source_package_path) {
    auto ir_module = this->CompileProgram(prajna_source_package_path, false);
    for (auto ir_function : ir_module->functions) {
        try {
            if (ir_function->annotation_dict.count("test")) {
                auto function_pointer = GetSymbolValue(ir_function->Fullname());
                print_callback("test function: " + ir_function->Name() + "\n");
                jit_engine->CatchRuntimeError();
                reinterpret_cast<void (*)(void)>(function_pointer)();
            }
        } catch (RuntimeError error) {
            logger->Error("test function: " + ir_function->Name() + " failed",
                          ir_function->source_location);
        }
    }
}

std::shared_ptr<ir::Module> Compiler::CompileProgram(
    std::filesystem::path prajna_source_package_path, bool is_interpreter) {
    std::filesystem::path prajna_source_path;
    std::filesystem::path prajna_directory_path;
    for (auto package_directory : package_directories) {
        auto tmp_path =
            std::filesystem::current_path() / package_directory / prajna_source_package_path;
        if (std::filesystem::exists(tmp_path)) {
            prajna_directory_path = std::filesystem::current_path() / package_directory;
            prajna_source_path = tmp_path;
            break;
        }
    }

    if (prajna_source_path.empty()) {
        logger->Error(
            fmt::format("{} is invalid program file\n", prajna_source_package_path.string()));
        throw CompileError();
        return nullptr;
    }

    auto current_symbol_table =
        CreateSymbolTableTree(_symbol_table, prajna_source_package_path.string());
    current_symbol_table->directory_path =
        prajna_directory_path / current_symbol_table->directory_path;

    std::ifstream ifs(prajna_source_path.string());
    if (ifs.good()) {
        std::string code((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        return this->CompileCode(code, current_symbol_table, prajna_source_path.string(),
                                 is_interpreter);
    } else {
        logger->Error("invalid program");
        return nullptr;
    }
}

Compiler::~Compiler() {
    this->_symbol_table->Each([](lowering::Symbol symbol) {
        std::visit(overloaded{[](auto) {},
                              [](std::shared_ptr<ir::Module> ir_module) {
                                  auto ir_values = transform::utility::GetAll<ir::Value>(ir_module);
                                  for (auto ir_value : ir_values) {
                                      ir_value->Finalize();
                                  }
                              }},
                   symbol);
    });

    this->_symbol_table->Finalize();
}

}  // namespace prajna
