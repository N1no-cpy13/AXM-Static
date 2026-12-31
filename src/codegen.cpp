// src/codegen.cpp  -  AST to LLVM IR to executable
#include "codegen.hpp"

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <unordered_map>

#include <llvm/Config/llvm-config.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>

namespace {

using llvm::BasicBlock;
using llvm::Value;

class CodeGen {
public:
    llvm::LLVMContext context;
    llvm::Module module{"axms", context};

    void generate(const Program& program) {
        // declare every task first so calls can point forward
        for (const Task& task : program.tasks) {
            signatures[task.name] = &task;
            std::vector<llvm::Type*> params;
            for (const Param& p : task.params) params.push_back(typeOf(p.type));
            auto* signature =
                llvm::FunctionType::get(typeOf(task.returnType), params, false);
            tasks[task.name] = llvm::Function::Create(
                signature, llvm::Function::InternalLinkage, "axm_" + task.name, module);
        }

        for (const Task& task : program.tasks) {
            startFunction(tasks[task.name]);
            returnType = task.returnType;
            size_t i = 0;
            for (llvm::Argument& arg : function->args()) {
                const std::string& name = task.params[i++].name;
                auto* slot = newSlot(arg.getType(), name);
                builder.CreateStore(&arg, slot);
                scopes.back()[name] = {slot, task.params[i - 1].type};
            }
            for (const auto& s : task.body) statement(*s);
            if (!terminated()) {
                // the checker guarantees a value-returning task never gets here
                if (task.returnType == Type::Void) {
                    freeFrom(0);
                    builder.CreateRetVoid();
                }
                else {
                    builder.CreateUnreachable();
                }
            }
        }

        // top-level statements become main()
        auto* mainType = llvm::FunctionType::get(builder.getInt32Ty(), false);
        startFunction(llvm::Function::Create(
            mainType, llvm::Function::ExternalLinkage, "main", module));
        for (const auto& s : program.statements) statement(*s);
        if (!terminated()) {
            freeFrom(0);
            builder.CreateRet(builder.getInt32(0));
        }

        std::string problems;
        llvm::raw_string_ostream stream(problems);
        if (llvm::verifyModule(module, &stream))
            throw std::runtime_error("internal compiler error: " + stream.str());
    }

private:
    llvm::IRBuilder<> builder{context};
    llvm::Function* function = nullptr;
    std::unordered_map<std::string, llvm::Function*> tasks;
    std::unordered_map<std::string, const Task*> signatures;
    struct Variable { llvm::AllocaInst* slot; Type type; };
    std::vector<std::unordered_map<std::string, Variable>> scopes;
    Type returnType;
    // depth: the scopes that BREAK and CONTINUE leave start here
    struct Loop { BasicBlock* next; BasicBlock* end; size_t depth; };
    std::vector<Loop> loops;

    llvm::Type* typeOf(Type type) {
        // a nullable value is {has a value, value}
        if (type.nullable)
            return llvm::StructType::get(context,
                                         {builder.getInt1Ty(), typeOf(type.notNull())});
        if (type.list || type.dict) return builder.getPtrTy();
        if (isInteger(type)) return builder.getIntNTy(bitsOf(type));
        switch (type.kind) {
            case Type::Float32: return builder.getFloatTy();
            case Type::Float64: return builder.getDoubleTy();
            case Type::Bool: return builder.getInt1Ty();
            case Type::Char: return builder.getInt8Ty();
            case Type::Str: return builder.getPtrTy();
            default: return builder.getVoidTy();
        }
    }

    // bytes taken by one list item
    static int itemSize(Type type) {
        if (isInteger(type)) return bitsOf(type) / 8;
        if (type == Type::Float32) return 4;
        if (type == Type::Bool || type == Type::Char) return 1;
        return 8;
    }

    void startFunction(llvm::Function* f) {
        function = f;
        scopes.assign(1, {});
        builder.SetInsertPoint(newBlock("entry"));
    }

    BasicBlock* newBlock(const char* name) {
        return BasicBlock::Create(context, name, function);
    }

    bool terminated() { return builder.GetInsertBlock()->getTerminator() != nullptr; }

    // all variables live in the entry block, so loops do not grow the stack
    llvm::AllocaInst* newSlot(llvm::Type* type, const std::string& name) {
        BasicBlock& entry = function->getEntryBlock();
        llvm::IRBuilder<> top(&entry, entry.begin());
        return top.CreateAlloca(type, nullptr, name);
    }

    Variable find(const std::string& name) {
        for (auto scope = scopes.rbegin(); scope != scopes.rend(); ++scope) {
            const auto it = scope->find(name);
            if (it != scope->end()) return it->second;
        }
        throw std::runtime_error("internal compiler error: unknown " + name);
    }

    Value* runtime(const std::string& name, llvm::Type* result,
                   const std::vector<Value*>& args) {
        std::vector<llvm::Type*> types;
        for (Value* a : args) types.push_back(a->getType());
        auto* type = llvm::FunctionType::get(result, types, false);
        return builder.CreateCall(module.getOrInsertFunction(name, type), args);
    }

    void callRuntime(const std::string& name, const std::vector<Value*>& args) {
        runtime(name, builder.getVoidTy(), args);
    }

    // ---------- ownership and NULL ----------
    // STR, LIST, and DICT live on the heap: every variable owns its own copy
    static std::string heapName(Type type) {
        return type.list ? "axms_list" : type.dict ? "axms_dict" : "axms_str";
    }

    Value* pointerOf(Value* value, Type type) {
        return type.nullable ? builder.CreateExtractValue(value, 1) : value;
    }

    // frees a value that nothing will keep (does nothing for other types)
    void release(Value* value, Type type) {
        if (type.managed())
            callRuntime(heapName(type) + "_free", {pointerOf(value, type)});
    }

    // a new heap value that someone must free: anything but a variable or literal text
    static bool temporary(const Expr& e) {
        return e.type.managed() && e.kind != Expr::Kind::Name &&
               e.kind != Expr::Kind::Str && e.kind != Expr::Kind::Null;
    }

    // for values that were only looked at
    void discard(const Expr& e, Value* value) {
        if (temporary(e)) release(value, e.type);
    }

    // a value to be stored, passed, or returned as 'target'
    Value* owned(const Expr& e, Type target) {
        Value* value = expression(e);
        if (e.type.managed() && !temporary(e) && e.kind != Expr::Kind::Null) {
            Value* copy = runtime(heapName(e.type) + "_copy", builder.getPtrTy(),
                                  {pointerOf(value, e.type)});
            value = e.type.nullable ? builder.CreateInsertValue(value, copy, 1) : copy;
        }
        if (target.nullable && !e.type.nullable) {
            Value* wrapped = llvm::Constant::getNullValue(typeOf(target));
            wrapped = builder.CreateInsertValue(wrapped, builder.getInt1(true), 0);
            value = builder.CreateInsertValue(wrapped, value, 1);
        }
        return value;
    }

    // frees what every scope from 'depth' inwards owns
    void freeFrom(size_t depth) {
        for (size_t i = depth; i < scopes.size(); ++i)
            for (const auto& entry : scopes[i]) freeVariable(entry.second);
    }

    void freeVariable(const Variable& v) {
        if (v.type.managed())
            release(builder.CreateLoad(v.slot->getAllocatedType(), v.slot), v.type);
    }

    // stop the program with a message when 'bad' is true
    void failIf(Value* bad, int line, const std::string& message) {
        BasicBlock* error = newBlock("error");
        BasicBlock* ok = newBlock("ok");
        builder.CreateCondBr(bad, error, ok);
        builder.SetInsertPoint(error);
        callRuntime("axms_fail",
                    {builder.getInt32(line), builder.CreateGlobalStringPtr(message)});
        builder.CreateUnreachable();
        builder.SetInsertPoint(ok);
    }

    // ---------- statements ----------
    void block(const Block& statements) {
        scopes.emplace_back();
        for (const auto& s : statements) {
            if (terminated()) break;  // code after RETURN, BREAK, CONTINUE
            statement(*s);
        }
        if (!terminated()) freeFrom(scopes.size() - 1);
        scopes.pop_back();
    }

    void statement(const Stmt& s) {
        if (terminated()) return;
        switch (s.kind) {
            case Stmt::Kind::VarDecl: {
                Value* value = owned(*s.expr, s.type);
                auto* slot = newSlot(typeOf(s.type), s.name);
                builder.CreateStore(value, slot);
                scopes.back()[s.name] = {slot, s.type};
                break;
            }
            case Stmt::Kind::Assign: assign(s); break;
            case Stmt::Kind::If: ifStatement(s); break;
            case Stmt::Kind::While: whileStatement(s); break;
            case Stmt::Kind::For:
                if (s.type.list || s.type.dict) forEach(s);
                else forStatement(s);
                break;
            case Stmt::Kind::Return:
                if (s.expr) {
                    Value* value = owned(*s.expr, returnType);
                    freeFrom(0);
                    builder.CreateRet(value);
                } else {
                    freeFrom(0);
                    builder.CreateRetVoid();
                }
                break;
            case Stmt::Kind::Break:
                freeFrom(loops.back().depth);
                builder.CreateBr(loops.back().end);
                break;
            case Stmt::Kind::Continue:
                freeFrom(loops.back().depth);
                builder.CreateBr(loops.back().next);
                break;
            case Stmt::Kind::Say: {
                // evaluate everything first: a called CUE may print too
                std::vector<Value*> values;
                for (const auto& part : s.parts) values.push_back(expression(*part));
                callRuntime("axms_begin", {});
                for (size_t i = 0; i < values.size(); ++i)
                    print(values[i], s.parts[i]->type);
                callRuntime("axms_end", {});
                for (size_t i = 0; i < values.size(); ++i) discard(*s.parts[i], values[i]);
                break;
            }
            case Stmt::Kind::Switch: switchStatement(s); break;
            case Stmt::Kind::Case: break;  // handled by Switch
            case Stmt::Kind::Expression: {
                Value* value = expression(*s.expr);
                discard(*s.expr, value);
                break;
            }
        }
    }

    // the operator of +=, -=, ... on the old value and the new one
    Value* combine(const std::string& op, Value* old, const Expr& right, Value* value,
                   Type type, int line) {
        if (type != Type::Str) return arithmetic(op, old, value, type, line);
        Value* joined = concat(old, value);
        discard(right, value);
        return joined;
    }

    Value* concat(Value* a, Value* b) {
        return runtime("axms_str_concat", builder.getPtrTy(), {a, b});
    }

    void assign(const Stmt& s) {
        const Variable variable = find(s.name);
        const std::string op = s.op.substr(0, 1);

        if (s.target) {  // name[i] = value, name[i][j] = value
            const Expr& source = *s.target->args[0];
            const Expr& subscript = *s.target->args[1];
            const Type item = s.target->type;
            Value* value = s.op == "=" ? owned(*s.expr, item) : expression(*s.expr);
            Path path = prepare(source);
            Value* key = expression(subscript);
            // the address is taken last: the expressions above may resize it
            Value* holder = walk(path);
            Value* address;
            if (!source.type.dict)
                address = itemAddress(holder, key, s.line);
            else if (s.op == "=")  // adds the key when it is new
                address = runtime("axms_dict_slot", builder.getPtrTy(),
                                  {holder, keyBits(key, subscript.type)});
            else
                address = dictFind(holder, key, subscript.type, s.line);
            if (source.type.dict) discard(subscript, key);

            if (s.op != "=") {
                Value* old = builder.CreateLoad(typeOf(item), address);
                value = combine(op, old, *s.expr, value, item, s.line);
                release(old, item);
            } else if (item.managed()) {
                release(builder.CreateLoad(typeOf(item), address), item);
            }
            builder.CreateStore(value, address);
            return;
        }

        Value* value;
        if (s.op != "=") {  // numbers and STR
            Value* right = expression(*s.expr);
            Value* old = builder.CreateLoad(variable.slot->getAllocatedType(), variable.slot);
            // a checked nullable value is still stored as {has a value, value}
            Value* current = pointerOf(old, variable.type);
            value = combine(op, current, *s.expr, right, variable.type.notNull(), s.line);
            release(current, variable.type.notNull());
            if (variable.type.nullable)
                value = builder.CreateInsertValue(old, value, 1);
        } else {
            value = owned(*s.expr, variable.type);  // copy first: a = a
            freeVariable(variable);
        }
        builder.CreateStore(value, variable.slot);
    }

    // ---------- DICT keys travel as 64 bits ----------
    Value* keyBits(Value* key, Type type) {
        if (type == Type::Str) return builder.CreatePtrToInt(key, builder.getInt64Ty());
        return builder.CreateZExt(key, builder.getInt64Ty());
    }

    Value* dictFind(Value* dict, Value* key, Type keyType, int line) {
        return runtime("axms_dict_at", builder.getPtrTy(),
                       {dict, keyBits(key, keyType), builder.getInt32(line)});
    }

    Value* itemAddress(Value* list, Value* index, int line) {
        return runtime("axms_list_at", builder.getPtrTy(),
                       {list, index, builder.getInt32(line)});
    }

    void print(Value* value, Type type) {
        if (isSigned(type)) {
            callRuntime("axms_int", {builder.CreateSExt(value, builder.getInt64Ty())});
        } else if (isUnsigned(type)) {
            callRuntime("axms_uint", {builder.CreateZExt(value, builder.getInt64Ty())});
        } else if (type == Type::Float32) {
            callRuntime("axms_float32",
                        {builder.CreateFPExt(value, builder.getDoubleTy())});
        } else if (type == Type::Float64) {
            callRuntime("axms_float", {value});
        } else if (type == Type::Bool) {
            callRuntime("axms_bool",
                        {builder.CreateZExt(value, builder.getInt32Ty())});
        } else if (type == Type::Char) {
            callRuntime("axms_char", {builder.CreateZExt(value, builder.getInt32Ty())});
        } else if (type == Type::Str) {
            callRuntime("axms_str", {value});
        }
    }

    void ifStatement(const Stmt& s) {
        Value* condition = expression(*s.expr);
        BasicBlock* then = newBlock("then");
        BasicBlock* other = newBlock("else");
        BasicBlock* end = newBlock("endif");
        builder.CreateCondBr(condition, then, other);

        builder.SetInsertPoint(then);
        block(s.body);
        if (!terminated()) builder.CreateBr(end);

        builder.SetInsertPoint(other);
        block(s.elseBody);
        if (!terminated()) builder.CreateBr(end);

        builder.SetInsertPoint(end);
        if (end->hasNPredecessors(0)) builder.CreateUnreachable();
    }

    void switchStatement(const Stmt& s) {
        Value* subject = expression(*s.expr);  // evaluated once
        BasicBlock* end = newBlock("endswitch");

        for (const auto& c : s.body) {
            BasicBlock* body = newBlock("case");
            BasicBlock* next = newBlock("nextcase");
            builder.CreateCondBr(
                builder.CreateICmpEQ(subject, expression(*c->expr)), body, next);
            builder.SetInsertPoint(body);
            block(c->body);
            if (!terminated()) builder.CreateBr(end);
            builder.SetInsertPoint(next);
        }

        block(s.elseBody);
        if (!terminated()) builder.CreateBr(end);
        builder.SetInsertPoint(end);
        if (end->hasNPredecessors(0)) builder.CreateUnreachable();
    }

    void whileStatement(const Stmt& s) {
        BasicBlock* test = newBlock("while");
        BasicBlock* body = newBlock("do");
        BasicBlock* end = newBlock("endwhile");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        builder.CreateCondBr(expression(*s.expr), body, end);

        builder.SetInsertPoint(body);
        loops.push_back({test, end, scopes.size()});
        block(s.body);
        loops.pop_back();
        if (!terminated()) builder.CreateBr(test);

        builder.SetInsertPoint(end);
    }

    void forStatement(const Stmt& s) {
        Value* limit = expression(*s.expr);  // evaluated once
        // hidden counter: assigning to the loop variable cannot break the loop
        auto* counter = newSlot(builder.getInt64Ty(), "counter");
        auto* variable = newSlot(builder.getInt64Ty(), s.name);
        builder.CreateStore(builder.getInt64(0), counter);

        BasicBlock* test = newBlock("for");
        BasicBlock* body = newBlock("body");
        BasicBlock* step = newBlock("step");
        BasicBlock* end = newBlock("endfor");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        Value* i = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateCondBr(builder.CreateICmpSLT(i, limit), body, end);

        builder.SetInsertPoint(body);
        builder.CreateStore(builder.CreateLoad(builder.getInt64Ty(), counter), variable);
        scopes.emplace_back();
        scopes.back()[s.name] = {variable, Type::Int64};
        loops.push_back({step, end, scopes.size() - 1});
        block(s.body);
        loops.pop_back();
        scopes.pop_back();
        if (!terminated()) builder.CreateBr(step);

        builder.SetInsertPoint(step);
        Value* current = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateStore(builder.CreateAdd(current, builder.getInt64(1)), counter);
        builder.CreateBr(test);

        builder.SetInsertPoint(end);
    }

    // FOR (x IN list) and FOR (key IN dict) run over a copy,
    // so the collection may change inside the loop
    void forEach(const Stmt& s) {
        Type item = s.type.element();
        Type listType = s.type;
        Value* list;
        if (s.type.dict) {  // a list of the keys
            item = s.type.keyType();
            listType = Type(item.kind, true);
            Value* dict = expression(*s.expr);
            list = runtime("axms_dict_keys", builder.getPtrTy(),
                           {dict, builder.getInt64(itemSize(item))});
            discard(*s.expr, dict);
        } else {
            list = owned(*s.expr, listType);
        }
        scopes.emplace_back();
        auto* holder = newSlot(builder.getPtrTy(), "each");
        builder.CreateStore(list, holder);
        scopes.back()["$each"] = {holder, listType};  // freed on RETURN too

        auto* counter = newSlot(builder.getInt64Ty(), "counter");
        auto* variable = newSlot(typeOf(item), s.name);
        builder.CreateStore(builder.getInt64(0), counter);

        BasicBlock* test = newBlock("for");
        BasicBlock* body = newBlock("body");
        BasicBlock* step = newBlock("step");
        BasicBlock* end = newBlock("endfor");
        builder.CreateBr(test);

        builder.SetInsertPoint(test);
        Value* length = runtime("axms_list_length", builder.getInt64Ty(),
                                {builder.CreateLoad(builder.getPtrTy(), holder)});
        Value* i = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateCondBr(builder.CreateICmpSLT(i, length), body, end);

        builder.SetInsertPoint(body);
        Value* address = itemAddress(builder.CreateLoad(builder.getPtrTy(), holder),
                                     builder.CreateLoad(builder.getInt64Ty(), counter),
                                     s.line);
        Value* current_item = builder.CreateLoad(typeOf(item), address);
        if (item.managed())  // the loop variable owns a copy, like any variable
            current_item = runtime(heapName(item) + "_copy", builder.getPtrTy(), {current_item});
        builder.CreateStore(current_item, variable);
        scopes.emplace_back();
        scopes.back()[s.name] = {variable, item};
        loops.push_back({step, end, scopes.size() - 1});
        block(s.body);
        loops.pop_back();
        if (!terminated()) freeFrom(scopes.size() - 1);
        scopes.pop_back();
        if (!terminated()) builder.CreateBr(step);

        builder.SetInsertPoint(step);
        Value* current = builder.CreateLoad(builder.getInt64Ty(), counter);
        builder.CreateStore(builder.CreateAdd(current, builder.getInt64(1)), counter);
        builder.CreateBr(test);

        builder.SetInsertPoint(end);
        freeFrom(scopes.size() - 1);
        scopes.pop_back();
    }

    // ---------- expressions ----------
    Value* expression(const Expr& e) {
        switch (e.kind) {
            case Expr::Kind::Int:
                return llvm::ConstantInt::get(typeOf(e.type),
                                              std::stoull(e.text));
            case Expr::Kind::Float:
                return llvm::ConstantFP::get(typeOf(e.type), e.text);
            case Expr::Kind::Char:
                return builder.getInt8(static_cast<uint8_t>(e.text[0]));
            case Expr::Kind::Str: return builder.CreateGlobalStringPtr(e.text);
            case Expr::Kind::Bool: return builder.getInt1(e.text == "TRUE");
            case Expr::Kind::Name: {
                const Variable v = find(e.text);
                Value* value = builder.CreateLoad(v.slot->getAllocatedType(), v.slot);
                // the checker proved it is not NULL here
                if (v.type.nullable && !e.type.nullable)
                    value = builder.CreateExtractValue(value, 1);
                return value;
            }
            case Expr::Kind::Null:
                return llvm::Constant::getNullValue(typeOf(e.type));
            case Expr::Kind::List: return listLiteral(e);
            case Expr::Kind::Dict: return dictLiteral(e);
            case Expr::Kind::Index: return index(e);
            case Expr::Kind::Method: return method(e);
            case Expr::Kind::Unary: return unary(e);
            case Expr::Kind::Binary: return binary(e);
            case Expr::Kind::Call: return call(e);
        }
        return nullptr;
    }

    Value* listLiteral(const Expr& e) {
        const Type item = e.type.element();
        std::vector<Value*> items;
        for (const auto& arg : e.args) items.push_back(owned(*arg, item));
        Value* list = runtime("axms_list_new", builder.getPtrTy(),
                              {builder.getInt64(itemSize(item)),
                               builder.getInt64(items.size()),
                               builder.getInt32(item.list ? 2 : item == Type::Str)});
        for (size_t i = 0; i < items.size(); ++i)
            builder.CreateStore(items[i], itemAddress(list, builder.getInt64(i), e.line));
        return list;
    }

    Value* dictLiteral(const Expr& e) {
        const Type keyType = e.type.keyType();
        const Type item = e.type.element();
        Value* dict = runtime("axms_dict_new", builder.getPtrTy(),
                              {builder.getInt32(keyType == Type::Str),
                               builder.getInt32(item == Type::Str)});
        for (size_t i = 0; i < e.args.size(); i += 2) {
            Value* key = expression(*e.args[i]);
            Value* value = owned(*e.args[i + 1], item);
            Value* address = runtime("axms_dict_slot", builder.getPtrTy(),
                                     {dict, keyBits(key, keyType)});
            discard(*e.args[i], key);
            // a repeated key keeps the last value
            if (item.managed()) release(builder.CreateLoad(typeOf(item), address), item);
            builder.CreateStore(value, address);
        }
        return dict;
    }

    // 'root[i][j]' looked at in place, without copying the inner lists.
    // prepare() runs every user expression; walk() then only follows pointers,
    // so nothing can free a list in between.
    struct Path {
        const Expr* root;
        Value* value;
        std::vector<const Expr*> steps;  // Index expressions, outermost list first
        std::vector<Value*> positions;
    };

    Path prepare(const Expr& e) {
        Path path;
        const Expr* node = &e;
        while (node->kind == Expr::Kind::Index && node->args[0]->type.list) {
            path.steps.insert(path.steps.begin(), node);
            node = node->args[0].get();
        }
        path.root = node;
        path.value = expression(*node);
        for (const Expr* step : path.steps)
            path.positions.push_back(expression(*step->args[1]));
        return path;
    }

    Value* walk(const Path& path) {
        Value* value = path.value;
        for (size_t i = 0; i < path.steps.size(); ++i)
            value = builder.CreateLoad(
                typeOf(path.steps[i]->type),
                itemAddress(value, path.positions[i], path.steps[i]->line));
        return value;
    }

    Value* index(const Expr& e) {
        const Expr& source = *e.args[0];
        Value* result;
        if (source.type.list) {
            Path path = prepare(e);
            result = walk(path);
            if (e.type.managed())  // a copy: the item may be removed or replaced
                result = runtime(heapName(e.type) + "_copy", builder.getPtrTy(), {result});
            discard(*path.root, path.value);
            return result;
        }

        Path path = prepare(source);  // a STR or a DICT
        Value* position = expression(*e.args[1]);
        Value* holder = walk(path);
        if (source.type == Type::Str) {
            result = runtime("axms_str_at", builder.getInt8Ty(),
                             {holder, position, builder.getInt32(e.line)});
        } else {
            result = builder.CreateLoad(typeOf(e.type),
                                        dictFind(holder, position, e.args[1]->type, e.line));
            if (e.type.managed())
                result = runtime("axms_str_copy", builder.getPtrTy(), {result});
        }
        discard(*e.args[1], position);
        discard(*path.root, path.value);
        return result;
    }

    Value* method(const Expr& e) {
        const Expr& source = *e.args[0];
        Path path = prepare(source);
        if (e.text == "LEN") {
            Value* length = runtime(heapName(source.type) + "_length",
                                    builder.getInt64Ty(), {walk(path)});
            discard(*path.root, path.value);
            return length;
        }
        if (e.text == "PUSH") {
            Value* value = owned(*e.args[1], source.type.element());
            Value* list = walk(path);
            builder.CreateStore(value,
                                runtime("axms_list_push", builder.getPtrTy(), {list}));
            return nullptr;
        }
        if (e.text == "POP") {  // the item now belongs to whoever receives it
            Value* address = runtime("axms_list_pop", builder.getPtrTy(),
                                     {walk(path), builder.getInt32(e.line)});
            return builder.CreateLoad(typeOf(e.type), address);
        }

        const Expr& key = *e.args[1];  // HAS or REMOVE
        Value* value = expression(key);
        Value* holder = walk(path);
        Value* result = nullptr;
        if (e.text == "HAS") {
            Value* found = runtime("axms_dict_has", builder.getInt32Ty(),
                                   {holder, keyBits(value, key.type)});
            result = builder.CreateICmpNE(found, builder.getInt32(0));
        } else {
            callRuntime("axms_dict_remove",
                        {holder, keyBits(value, key.type), builder.getInt32(e.line)});
        }
        discard(key, value);
        discard(*path.root, path.value);
        return result;
    }

    // x == NULL and x != NULL
    Value* nullTest(const Expr& e) {
        const bool leftNull = e.args[0]->kind == Expr::Kind::Null;
        const Expr& other = *e.args[leftNull ? 1 : 0];
        Value* value = expression(other);
        Value* has = builder.CreateExtractValue(value, 0);
        discard(other, value);
        return e.text == "!=" ? has : builder.CreateNot(has);
    }

    Value* unary(const Expr& e) {
        const Expr& operand = *e.args[0];
        if (e.text == "-" && operand.kind == Expr::Kind::Int)
            return llvm::ConstantInt::get(typeOf(e.type),
                                          0 - std::stoull(operand.text));
        Value* value = expression(operand);
        if (e.text == "NOT") return builder.CreateNot(value);
        if (isFloating(e.type)) return builder.CreateFNeg(value);
        return arithmetic("-", llvm::ConstantInt::get(value->getType(), 0), value,
                          e.type, e.line);
    }

    Value* binary(const Expr& e) {
        const std::string& op = e.text;
        if (op == "AND" || op == "OR") return logic(e);
        if (e.args[0]->kind == Expr::Kind::Null || e.args[1]->kind == Expr::Kind::Null)
            return nullTest(e);

        Value* a = expression(*e.args[0]);
        Value* b = expression(*e.args[1]);
        if (e.type == Type::Str) {  // text + text
            Value* joined = concat(a, b);
            discard(*e.args[0], a);
            discard(*e.args[1], b);
            return joined;
        }
        using P = llvm::CmpInst::Predicate;
        const Type type = e.args[0]->type;
        const bool real = isFloating(type);
        const bool u = isUnsigned(type);
        const auto pick = [&](P f, P s, P us) { return real ? f : u ? us : s; };
        if (op == "==") return builder.CreateCmp(real ? P::FCMP_OEQ : P::ICMP_EQ, a, b);
        if (op == "!=") return builder.CreateCmp(real ? P::FCMP_UNE : P::ICMP_NE, a, b);
        if (op == "<") return builder.CreateCmp(pick(P::FCMP_OLT, P::ICMP_SLT, P::ICMP_ULT), a, b);
        if (op == ">") return builder.CreateCmp(pick(P::FCMP_OGT, P::ICMP_SGT, P::ICMP_UGT), a, b);
        if (op == "<=") return builder.CreateCmp(pick(P::FCMP_OLE, P::ICMP_SLE, P::ICMP_ULE), a, b);
        if (op == ">=") return builder.CreateCmp(pick(P::FCMP_OGE, P::ICMP_SGE, P::ICMP_UGE), a, b);
        return arithmetic(op, a, b, e.type, e.line);
    }

    // AND / OR skip the right side when the left side already decides
    Value* logic(const Expr& e) {
        const bool isAnd = e.text == "AND";
        Value* left = expression(*e.args[0]);
        BasicBlock* from = builder.GetInsertBlock();
        BasicBlock* right = newBlock("right");
        BasicBlock* end = newBlock("endlogic");
        builder.CreateCondBr(left, isAnd ? right : end, isAnd ? end : right);

        builder.SetInsertPoint(right);
        Value* other = expression(*e.args[1]);
        BasicBlock* rightEnd = builder.GetInsertBlock();
        builder.CreateBr(end);

        builder.SetInsertPoint(end);
        llvm::PHINode* result = builder.CreatePHI(builder.getInt1Ty(), 2);
        result->addIncoming(builder.getInt1(!isAnd), from);
        result->addIncoming(other, rightEnd);
        return result;
    }

    Value* arithmetic(const std::string& op, Value* a, Value* b, Type type, int line) {
        if (isFloating(type)) {
            if (op == "+") return builder.CreateFAdd(a, b);
            if (op == "-") return builder.CreateFSub(a, b);
            if (op == "*") return builder.CreateFMul(a, b);
            failIf(builder.CreateFCmpOEQ(b, llvm::ConstantFP::get(b->getType(), 0.0)),
                   line, "Division by zero");
            return op == "/" ? builder.CreateFDiv(a, b) : builder.CreateFRem(a, b);
        }

        const bool u = isUnsigned(type);
        const std::string overflowed = std::string(typeName(type)) + " overflow";
        if (op == "/" || op == "%") {
            failIf(builder.CreateICmpEQ(b, llvm::ConstantInt::get(b->getType(), 0)),
                   line, "Division by zero");
            if (u) return op == "/" ? builder.CreateUDiv(a, b) : builder.CreateURem(a, b);
            Value* smallest = llvm::ConstantInt::get(
                context, llvm::APInt::getSignedMinValue(bitsOf(type)));
            failIf(builder.CreateAnd(
                       builder.CreateICmpEQ(a, smallest),
                       builder.CreateICmpEQ(b, llvm::ConstantInt::getSigned(b->getType(), -1))),
                   line, overflowed);
            return op == "/" ? builder.CreateSDiv(a, b) : builder.CreateSRem(a, b);
        }

        namespace I = llvm::Intrinsic;
        const I::ID id =
            op == "+" ? (u ? I::uadd_with_overflow : I::sadd_with_overflow)
            : op == "-" ? (u ? I::usub_with_overflow : I::ssub_with_overflow)
                        : (u ? I::umul_with_overflow : I::smul_with_overflow);
        Value* pair = builder.CreateBinaryIntrinsic(id, a, b);
        failIf(builder.CreateExtractValue(pair, 1), line, overflowed);
        return builder.CreateExtractValue(pair, 0);
    }

    // INT8(x), UINT32(x), FLOAT(x) ... stops the program if x does not fit
    Value* convert(Value* value, Type from, Type to, int line) {
        llvm::Type* target = typeOf(to);
        if (isFloating(to)) {
            if (isSigned(from)) return builder.CreateSIToFP(value, target);
            if (isUnsigned(from)) return builder.CreateUIToFP(value, target);
            return builder.CreateFPCast(value, target);
        }

        const std::string message =
            std::string("value does not fit in ") + typeName(to);
        const int bits = bitsOf(to);
        if (isFloating(from)) {
            llvm::Type* real = builder.getDoubleTy();
            Value* whole = builder.CreateUnaryIntrinsic(
                llvm::Intrinsic::trunc, builder.CreateFPExt(value, real));
            const double limit = std::ldexp(1.0, isSigned(to) ? bits - 1 : bits);
            const double lowest = isSigned(to) ? -limit : 0.0;
            Value* fits = builder.CreateAnd(
                builder.CreateFCmpOGE(whole, llvm::ConstantFP::get(real, lowest)),
                builder.CreateFCmpOLT(whole, llvm::ConstantFP::get(real, limit)));
            failIf(builder.CreateNot(fits), line, message);
            return isSigned(to) ? builder.CreateFPToSI(value, target)
                                : builder.CreateFPToUI(value, target);
        }

        // compare in 128 bits, where every integer type fits
        llvm::Type* wide = builder.getInt128Ty();
        Value* number = isSigned(from) ? builder.CreateSExt(value, wide)
                                       : builder.CreateZExt(value, wide);
        const llvm::APInt low = isSigned(to)
            ? llvm::APInt::getSignedMinValue(bits).sext(128)
            : llvm::APInt(128, 0);
        const llvm::APInt high = isSigned(to)
            ? llvm::APInt::getSignedMaxValue(bits).sext(128)
            : llvm::APInt::getMaxValue(bits).zext(128);
        failIf(builder.CreateOr(
                   builder.CreateICmpSLT(number, llvm::ConstantInt::get(context, low)),
                   builder.CreateICmpSGT(number, llvm::ConstantInt::get(context, high))),
               line, message);
        return builder.CreateTrunc(number, target);
    }

    // STR(x), written the same way SAY prints it
    Value* toText(Value* value, Type from) {
        std::string name = "axms_str_from_";
        if (isSigned(from)) {
            name += "int";
            value = builder.CreateSExt(value, builder.getInt64Ty());
        } else if (isUnsigned(from)) {
            name += "uint";
            value = builder.CreateZExt(value, builder.getInt64Ty());
        } else if (isFloating(from)) {
            name += from == Type::Float32 ? "float32" : "float";
            value = builder.CreateFPCast(value, builder.getDoubleTy());
        } else {
            name += from == Type::Bool ? "bool" : "char";
            value = builder.CreateZExt(value, builder.getInt32Ty());
        }
        return runtime(name, builder.getPtrTy(), {value});
    }

    Value* call(const Expr& e) {
        if (e.text == "SLEEP") {
            callRuntime("axms_sleep", {expression(*e.args[0])});
            return nullptr;
        }
        const Type target = typeFromName(e.text);
        if (target == Type::Str)
            return toText(expression(*e.args[0]), e.args[0]->type);
        if (target != Type::Void)
            return convert(expression(*e.args[0]), e.args[0]->type, target, e.line);

        // every argument is the callee's own copy
        const Task& task = *signatures.at(e.text);
        std::vector<Value*> args;
        for (size_t i = 0; i < e.args.size(); ++i)
            args.push_back(owned(*e.args[i], task.params[i].type));
        return builder.CreateCall(tasks.at(e.text), args);
    }
};

void optimize(llvm::Module& module) {
    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager groups;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder passes;
    passes.registerModuleAnalyses(modules);
    passes.registerCGSCCAnalyses(groups);
    passes.registerFunctionAnalyses(functions);
    passes.registerLoopAnalyses(loops);
    passes.crossRegisterProxies(loops, functions, groups, modules);
    passes.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2)
        .run(module, modules);
}

void writeObject(llvm::Module& module, const std::string& path) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    const std::string triple = llvm::sys::getDefaultTargetTriple();
    std::string error;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
    if (!target) throw std::runtime_error(error);

    std::unique_ptr<llvm::TargetMachine> machine(target->createTargetMachine(
        triple, "generic", "", llvm::TargetOptions(), llvm::Reloc::PIC_));
    module.setTargetTriple(triple);
    module.setDataLayout(machine->createDataLayout());
    optimize(module);

    std::error_code code;
    llvm::raw_fd_ostream out(path, code, llvm::sys::fs::OF_None);
    if (code) throw std::runtime_error("cannot write " + path + ": " + code.message());

#if LLVM_VERSION_MAJOR >= 18
    const auto fileType = llvm::CodeGenFileType::ObjectFile;
#else
    const auto fileType = llvm::CGFT_ObjectFile;  // name used before LLVM 18
#endif
    llvm::legacy::PassManager emitter;
    if (machine->addPassesToEmitFile(emitter, out, nullptr, fileType))
        throw std::runtime_error("this target cannot produce object files");
    emitter.run(module);
}

void link(const std::string& object, const std::string& output) {
    const auto linker = llvm::sys::findProgramByName("cc");
    if (!linker) throw std::runtime_error("linker 'cc' not found, install gcc or clang");

    // arguments are passed directly, no shell involved
    const std::vector<llvm::StringRef> args = {
        *linker, object, AXMS_RUNTIME_PATH, "-lm", "-o", output};
    std::string error;
    if (llvm::sys::ExecuteAndWait(*linker, args, std::nullopt, {}, 0, 0, &error) != 0)
        throw std::runtime_error("linking failed " + error);
}

}  // namespace

void compile(const Program& program, const std::string& outputPath, bool emitLlvm) {
    CodeGen generator;
    generator.generate(program);
    if (emitLlvm) {
        generator.module.print(llvm::outs(), nullptr);
        return;
    }

    llvm::SmallString<128> object;
    if (llvm::sys::fs::createTemporaryFile("axms", "o", object))
        throw std::runtime_error("cannot create a temporary file");
    const std::string path = object.str().str();
    try {
        writeObject(generator.module, path);
        link(path, outputPath);
    } catch (...) {
        llvm::sys::fs::remove(path);
        throw;
    }
    llvm::sys::fs::remove(path);
}