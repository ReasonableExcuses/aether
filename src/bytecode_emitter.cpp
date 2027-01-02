#include "aether/bytecode_emitter.h"
#include "aether/runtime.h"
#include "aether/module.h"

namespace aether {

class CaptureScanner : public ASTVisitor {
public:
    std::unordered_set<std::string> identifiers_in_nested_functions;
    std::vector<std::unordered_set<std::string>> scope_stack;
    bool inside_nested_function{false};
    bool uses_arguments{false};
    bool nested_has_direct_eval{false};
    uint32_t non_arrow_depth{0};

    bool IsShadowed(const std::string& name) const {
        for (auto it = scope_stack.rbegin(); it != scope_stack.rend(); ++it) {
            if (it->count(name)) return true;
        }
        return false;
    }

    void PushScope() { scope_stack.emplace_back(); }
    void PopScope() { scope_stack.pop_back(); }

    void RecordIdentifier(const std::string& name) {
        if (name.empty()) return;
        if (name == "arguments") {
            if (non_arrow_depth == 0) {
                uses_arguments = true;
                if (inside_nested_function && !IsShadowed(name)) {
                    identifiers_in_nested_functions.insert(name);
                }
            }
            return;
        }
        if (inside_nested_function && !IsShadowed(name)) {
            identifiers_in_nested_functions.insert(name);
        }
    }

    static void CollectHoistedVars(ASTNode* s, std::unordered_set<std::string>& out, bool top_level_in_fn) {
        if (!s) return;
        if (auto* v = dynamic_cast<VarDeclStmt*>(s)) {
            if (!v->IsLexical()) {
                out.insert(v->Name());
            } else if (top_level_in_fn) {
                out.insert(v->Name());
            }
        } else if (auto* f = dynamic_cast<FunctionDeclStmt*>(s)) {
            if (top_level_in_fn && !f->Name().empty()) {
                out.insert(f->Name());
            }
        } else if (auto* c = dynamic_cast<ClassDeclStmt*>(s)) {
            if (top_level_in_fn && !c->Name().empty()) {
                out.insert(c->Name());
            }
        } else if (auto* b = dynamic_cast<BlockStmt*>(s)) {
            bool child_top = top_level_in_fn && !b->IsLexicalScope();
            for (const auto& child : b->Statements()) {
                CollectHoistedVars(child.get(), out, child_top);
            }
        } else if (auto* for_s = dynamic_cast<ForStmt*>(s)) {
            CollectHoistedVars(for_s->Init(), out, false);
            CollectHoistedVars(for_s->Body(), out, false);
        } else if (auto* while_s = dynamic_cast<WhileStmt*>(s)) {
            CollectHoistedVars(while_s->Body(), out, false);
        } else if (auto* do_while_s = dynamic_cast<DoWhileStmt*>(s)) {
            CollectHoistedVars(do_while_s->Body(), out, false);
        } else if (auto* if_s = dynamic_cast<IfStmt*>(s)) {
            CollectHoistedVars(if_s->ThenBranch(), out, false);
            CollectHoistedVars(if_s->ElseBranch(), out, false);
        } else if (auto* sw_s = dynamic_cast<SwitchStmt*>(s)) {
            for (const auto& sw_case : sw_s->Cases()) {
                for (const auto& child : sw_case.statements) {
                    CollectHoistedVars(child.get(), out, false);
                }
            }
        } else if (auto* try_s = dynamic_cast<TryCatchStmt*>(s)) {
            CollectHoistedVars(try_s->TryBlock(), out, false);
            CollectHoistedVars(try_s->CatchBlock(), out, false);
            CollectHoistedVars(try_s->FinallyBlock(), out, false);
        } else if (auto* with_s = dynamic_cast<WithStmt*>(s)) {
            CollectHoistedVars(with_s->Body(), out, false);
        } else if (auto* lbl_s = dynamic_cast<LabeledStmt*>(s)) {
            CollectHoistedVars(lbl_s->Body(), out, false);
        } else if (auto* exp_s = dynamic_cast<ExportDeclStmt*>(s)) {
            CollectHoistedVars(exp_s->Declaration(), out, top_level_in_fn);
        }
    }

    static void CollectDirectLexicals(ASTNode* s, std::unordered_set<std::string>& out) {
        if (!s) return;
        if (auto* v = dynamic_cast<VarDeclStmt*>(s)) {
            if (v->IsLexical()) out.insert(v->Name());
        } else if (auto* f = dynamic_cast<FunctionDeclStmt*>(s)) {
            if (!f->Name().empty()) out.insert(f->Name());
        } else if (auto* c = dynamic_cast<ClassDeclStmt*>(s)) {
            if (!c->Name().empty()) out.insert(c->Name());
        } else if (auto* exp_s = dynamic_cast<ExportDeclStmt*>(s)) {
            CollectDirectLexicals(exp_s->Declaration(), out);
        }
    }

    void VisitNestedFunction(const std::string& expr_name,
                             const std::vector<std::string>& params,
                             bool has_rest,
                             const std::string& rest_param,
                             const std::vector<std::unique_ptr<Expr>>& defaults,
                             BlockStmt* body,
                             bool is_arrow) {
        bool prev = inside_nested_function;
        inside_nested_function = true;
        if (!is_arrow) non_arrow_depth++;

        // Param scope (defaults see params, rest, self-name, and inner `arguments`,
        // but NOT hoisted `var` bindings from the body).
        PushScope();
        auto& param_scope = scope_stack.back();
        if (!expr_name.empty()) param_scope.insert(expr_name);
        for (const auto& p : params) param_scope.insert(p);
        if (has_rest && !rest_param.empty()) param_scope.insert(rest_param);
        if (!is_arrow) param_scope.insert("arguments");

        for (const auto& d : defaults) {
            if (d) d->Accept(this);
        }

        // Function body scope (hoisted `var` + direct top-level function/class/lexical decls).
        PushScope();
        if (body) {
            for (const auto& s : body->Statements()) {
                CollectHoistedVars(s.get(), scope_stack.back(), true);
            }
            for (const auto& s : body->Statements()) {
                s->Accept(this);
            }
        }
        PopScope();
        PopScope();

        if (!is_arrow) non_arrow_depth--;
        inside_nested_function = prev;
    }

    void VisitLiteral(LiteralExpr*) override {}
    void VisitIdentifier(IdentifierExpr* node) override {
        RecordIdentifier(node->Name());
    }
    void VisitUnary(UnaryExpr* node) override { node->GetExpr()->Accept(this); }
    void VisitBinary(BinaryExpr* node) override {
        node->Lhs()->Accept(this);
        node->Rhs()->Accept(this);
    }
    void VisitAssign(AssignExpr* node) override {
        RecordIdentifier(node->Target());
        node->Value()->Accept(this);
    }
    void VisitArrayDestructureAssign(ArrayDestructureAssignExpr* node) override {
        for (const auto& n : node->Names()) {
            RecordIdentifier(n);
        }
        node->Value()->Accept(this);
    }
    void VisitUpdate(UpdateExpr* node) override {
        RecordIdentifier(node->Name());
    }
    void VisitPropertyAccess(PropertyAccessExpr* node) override { node->Object()->Accept(this); }
    void VisitPropertyAssign(PropertyAssignExpr* node) override {
        node->Object()->Accept(this);
        node->Value()->Accept(this);
    }
    void VisitCall(CallExpr* node) override {
        if (inside_nested_function) {
            if (auto* id = dynamic_cast<IdentifierExpr*>(node->Callee())) {
                if (id->Name() == "eval") {
                    nested_has_direct_eval = true;
                }
            }
        }
        node->Callee()->Accept(this);
        for (const auto& a : node->Args()) a->Accept(this);
    }
    void VisitNew(NewExpr* node) override {
        node->Callee()->Accept(this);
        for (const auto& a : node->Args()) a->Accept(this);
    }
    void VisitFunctionExpr(FunctionExpr* node) override {
        VisitNestedFunction(node->Name(), node->Params(), node->HasRest(), node->RestParam(),
                            node->ParamDefaults(), node->Body(), node->IsArrow());
    }
    void VisitObjectLiteral(ObjectLiteralExpr* node) override {
        for (const auto& p : node->Properties()) {
            if (p.computed_key) p.computed_key->Accept(this);
            if (p.value) p.value->Accept(this);
        }
    }
    void VisitArrayLiteral(ArrayLiteralExpr* node) override {
        for (const auto& el : node->Elements()) {
            if (el) el->Accept(this);
        }
    }
    void VisitIndexAccess(IndexAccessExpr* node) override {
        node->Object()->Accept(this);
        node->Index()->Accept(this);
    }
    void VisitIndexAssign(IndexAssignExpr* node) override {
        node->Object()->Accept(this);
        node->Index()->Accept(this);
        node->Value()->Accept(this);
    }
    void VisitCompoundPropertyAssign(CompoundPropertyAssignExpr* node) override {
        if (node->Object()) node->Object()->Accept(this);
        node->Rhs()->Accept(this);
    }
    void VisitCompoundIndexAssign(CompoundIndexAssignExpr* node) override {
        node->Object()->Accept(this);
        node->Index()->Accept(this);
        node->Rhs()->Accept(this);
    }
    void VisitPrivateAccess(PrivateAccessExpr* node) override {
        node->Object()->Accept(this);
    }
    void VisitCompoundAssign(CompoundAssignExpr* node) override {
        RecordIdentifier(node->Target());
        node->Rhs()->Accept(this);
    }
    void VisitCompoundPrivateAssign(CompoundPrivateAssignExpr* node) override {
        node->Object()->Accept(this);
        node->Rhs()->Accept(this);
    }
    void VisitUpdateProperty(UpdatePropertyExpr* node) override {
        node->Object()->Accept(this);
    }
    void VisitUpdateIndex(UpdateIndexExpr* node) override {
        node->Object()->Accept(this);
        node->Index()->Accept(this);
    }
    void VisitWith(WithStmt* node) override {
        node->Object()->Accept(this);
        node->Body()->Accept(this);
    }
    void VisitConditional(ConditionalExpr* node) override {
        node->Condition()->Accept(this);
        node->ThenBranch()->Accept(this);
        node->ElseBranch()->Accept(this);
    }
    void VisitTemplateLiteral(TemplateLiteralExpr* node) override {
        for (const auto& e : node->Expressions()) e->Accept(this);
    }
    void VisitOptionalPropertyAccess(OptionalPropertyAccessExpr* node) override {
        node->Object()->Accept(this);
    }
    void VisitOptionalIndexAccess(OptionalIndexAccessExpr* node) override {
        node->Object()->Accept(this);
        node->Index()->Accept(this);
    }
    void VisitOptionalCall(OptionalCallExpr* node) override {
        node->Callee()->Accept(this);
        for (const auto& a : node->Args()) a->Accept(this);
    }
    void VisitSpread(SpreadExpr* node) override {
        node->GetExpr()->Accept(this);
    }
    void VisitYield(YieldExpr* node) override {
        if (node->GetExpr()) node->GetExpr()->Accept(this);
    }
    void VisitAwait(AwaitExpr* node) override {
        if (node->GetExpr()) node->GetExpr()->Accept(this);
    }
    void VisitExprStmt(ExprStmt* node) override { node->GetExpr()->Accept(this); }
    void VisitVarDecl(VarDeclStmt* node) override {
        if (node->Initializer()) node->Initializer()->Accept(this);
    }
    void VisitBlock(BlockStmt* node) override {
        bool push = inside_nested_function && node->IsLexicalScope();
        if (push) {
            PushScope();
            for (const auto& s : node->Statements()) {
                CollectDirectLexicals(s.get(), scope_stack.back());
            }
        }
        for (const auto& s : node->Statements()) s->Accept(this);
        if (push) PopScope();
    }
    void VisitIf(IfStmt* node) override {
        node->Condition()->Accept(this);
        node->ThenBranch()->Accept(this);
        if (node->ElseBranch()) node->ElseBranch()->Accept(this);
    }
    void VisitWhile(WhileStmt* node) override {
        node->Condition()->Accept(this);
        node->Body()->Accept(this);
    }
    void VisitDoWhile(DoWhileStmt* node) override {
        node->Body()->Accept(this);
        node->Condition()->Accept(this);
    }
    void VisitFor(ForStmt* node) override {
        bool push = false;
        if (inside_nested_function) {
            if (auto* v = dynamic_cast<VarDeclStmt*>(node->Init())) {
                if (v->IsLexical()) {
                    PushScope();
                    scope_stack.back().insert(v->Name());
                    push = true;
                }
            } else if (auto* b = dynamic_cast<BlockStmt*>(node->Init())) {
                std::unordered_set<std::string> lexicals;
                for (const auto& s : b->Statements()) {
                    CollectDirectLexicals(s.get(), lexicals);
                }
                if (!lexicals.empty()) {
                    PushScope();
                    scope_stack.back() = std::move(lexicals);
                    push = true;
                }
            }
        }
        if (node->Init()) node->Init()->Accept(this);
        if (node->Cond()) node->Cond()->Accept(this);
        if (node->Update()) node->Update()->Accept(this);
        node->Body()->Accept(this);
        if (push) PopScope();
    }
    void VisitBreak(BreakStmt*) override {}
    void VisitContinue(ContinueStmt*) override {}
    void VisitSwitch(SwitchStmt* node) override {
        node->Discriminant()->Accept(this);
        if (inside_nested_function) {
            PushScope();
            for (const auto& c : node->Cases()) {
                for (const auto& s : c.statements) {
                    CollectDirectLexicals(s.get(), scope_stack.back());
                }
            }
        }
        for (const auto& c : node->Cases()) {
            if (c.test) c.test->Accept(this);
            for (const auto& s : c.statements) s->Accept(this);
        }
        if (inside_nested_function) PopScope();
    }
    void VisitDebugger(DebuggerStmt*) override {}
    void VisitFunctionDecl(FunctionDeclStmt* node) override {
        VisitNestedFunction("", node->Params(), node->HasRest(), node->RestParam(),
                            node->ParamDefaults(), node->Body(), false);
    }
    void VisitClassDecl(ClassDeclStmt* node) override {
        for (const auto& m : node->Methods()) {
            if (m->ComputedKey()) m->ComputedKey()->Accept(this);
            m->Accept(this);
        }
        if (node->SuperExpr()) node->SuperExpr()->Accept(this);
        for (const auto& f : node->Fields()) {
            if (f.computed_key) f.computed_key->Accept(this);
            if (f.initializer) {
                bool prev = inside_nested_function;
                if (!f.is_static) inside_nested_function = true;
                f.initializer->Accept(this);
                inside_nested_function = prev;
            }
        }
    }
    void VisitClassExpr(ClassExpr* node) override {
        bool push = inside_nested_function && !node->Name().empty();
        if (push) {
            PushScope();
            scope_stack.back().insert(node->Name());
        }
        for (const auto& m : node->Methods()) {
            if (m->ComputedKey()) m->ComputedKey()->Accept(this);
            m->Accept(this);
        }
        if (node->SuperExpr()) node->SuperExpr()->Accept(this);
        for (const auto& f : node->Fields()) {
            if (f.computed_key) f.computed_key->Accept(this);
            if (f.initializer) {
                bool prev = inside_nested_function;
                if (!f.is_static) inside_nested_function = true;
                f.initializer->Accept(this);
                inside_nested_function = prev;
            }
        }
        if (push) PopScope();
    }
    void VisitLabeled(LabeledStmt* node) override {
        if (node->Body()) node->Body()->Accept(this);
    }
    void VisitThrow(ThrowStmt* node) override { node->GetExpr()->Accept(this); }
    void VisitTryCatch(TryCatchStmt* node) override {
        node->TryBlock()->Accept(this);
        if (node->CatchBlock()) {
            bool push = inside_nested_function && !node->CatchParam().empty();
            if (push) {
                PushScope();
                scope_stack.back().insert(node->CatchParam());
            }
            node->CatchBlock()->Accept(this);
            if (push) PopScope();
        }
        if (node->FinallyBlock()) node->FinallyBlock()->Accept(this);
    }
    void VisitReturn(ReturnStmt* node) override {
        if (node->Value()) node->Value()->Accept(this);
    }
    void VisitImportMeta(ImportMetaExpr*) override {}
    void VisitDynamicImport(DynamicImportExpr* node) override {
        if (node->Specifier()) node->Specifier()->Accept(this);
    }
    void VisitImportDecl(ImportDeclStmt*) override {}
    void VisitExportDecl(ExportDeclStmt* node) override {
        if (node->Declaration()) node->Declaration()->Accept(this);
        if (node->DefaultExpr()) node->DefaultExpr()->Accept(this);
    }
    void VisitProgram(Program* node) override {
        for (const auto& s : node->Statements()) s->Accept(this);
    }
};

static bool HasUseStrictDirective(const std::vector<std::unique_ptr<Stmt>>& stmts) {
    for (const auto& s : stmts) {
        auto* es = dynamic_cast<ExprStmt*>(s.get());
        if (!es) break;
        auto* lit = dynamic_cast<LiteralExpr*>(es->GetExpr());
        if (!lit || !lit->Value().IsHeapObject() || !lit->Value().AsHeapObject()->IsString()) break;
        if (static_cast<JSString*>(lit->Value().AsHeapObject())->Value() == "use strict") {
            return true;
        }
    }
    return false;
}

void BytecodeEmitter::ScanAndSetupContextSlots(const std::vector<std::string>& params, ASTNode* body, const std::vector<std::unique_ptr<Expr>>* defaults) {
    context_slots_.clear();
    uses_arguments_ = false;
    if (!body) return;
    CaptureScanner scanner;
    if (defaults) {
        for (const auto& d : *defaults) {
            if (d) d->Accept(&scanner);
        }
    }
    body->Accept(&scanner);
    uses_arguments_ = scanner.uses_arguments;

    auto is_captured = [&](const std::string& name) {
        return scanner.nested_has_direct_eval || scanner.identifiers_in_nested_functions.count(name) > 0;
    };

    for (const auto& p : params) {
        if (is_captured(p)) {
            if (!context_slots_.count(p)) {
                uint16_t slot = static_cast<uint16_t>(context_slots_.size());
                context_slots_[p] = slot;
            }
        }
    }

    bool has_arguments_param = false;
    for (const auto& p : params) {
        if (p == "arguments") {
            has_arguments_param = true;
            break;
        }
    }
    if (uses_arguments_ && !has_arguments_param && is_captured("arguments")) {
        if (!context_slots_.count("arguments")) {
            uint16_t slot = static_cast<uint16_t>(context_slots_.size());
            context_slots_["arguments"] = slot;
        }
    }

    auto collect_decls = [&](auto& self, ASTNode* s) -> void {
        if (!s) return;
        if (auto* v = dynamic_cast<VarDeclStmt*>(s)) {
            if (is_captured(v->Name())) {
                if (!context_slots_.count(v->Name())) {
                    uint16_t slot = static_cast<uint16_t>(context_slots_.size());
                    context_slots_[v->Name()] = slot;
                }
            }
        } else if (auto* f = dynamic_cast<FunctionDeclStmt*>(s)) {
            if (is_captured(f->Name())) {
                if (!context_slots_.count(f->Name())) {
                    uint16_t slot = static_cast<uint16_t>(context_slots_.size());
                    context_slots_[f->Name()] = slot;
                }
            }
        } else if (auto* b = dynamic_cast<BlockStmt*>(s)) {
            for (const auto& child : b->Statements()) {
                self(self, child.get());
            }
        } else if (auto* prog = dynamic_cast<Program*>(s)) {
            for (const auto& child : prog->Statements()) {
                self(self, child.get());
            }
        } else if (auto* for_s = dynamic_cast<ForStmt*>(s)) {
            self(self, for_s->Init());
            self(self, for_s->Body());
        } else if (auto* while_s = dynamic_cast<WhileStmt*>(s)) {
            self(self, while_s->Body());
        } else if (auto* do_while_s = dynamic_cast<DoWhileStmt*>(s)) {
            self(self, do_while_s->Body());
        } else if (auto* if_s = dynamic_cast<IfStmt*>(s)) {
            self(self, if_s->ThenBranch());
            self(self, if_s->ElseBranch());
        } else if (auto* sw_s = dynamic_cast<SwitchStmt*>(s)) {
            for (const auto& c : sw_s->Cases()) {
                for (const auto& child : c.statements) {
                    self(self, child.get());
                }
            }
        } else if (auto* try_s = dynamic_cast<TryCatchStmt*>(s)) {
            self(self, try_s->TryBlock());
            self(self, try_s->CatchBlock());
            self(self, try_s->FinallyBlock());
        } else if (auto* with_s = dynamic_cast<WithStmt*>(s)) {
            self(self, with_s->Body());
        } else if (auto* lbl_s = dynamic_cast<LabeledStmt*>(s)) {
            self(self, lbl_s->Body());
        } else if (auto* exp_s = dynamic_cast<ExportDeclStmt*>(s)) {
            self(self, exp_s->Declaration());
        }
    };

    collect_decls(collect_decls, body);
}

BytecodeEmitter::VarResolution BytecodeEmitter::ResolveVariable(std::string_view name) {
    if (uninitialized_params_.count(std::string(name))) {
        throw std::runtime_error("ReferenceError: Cannot access '" + std::string(name) + "' before initialization");
    }
    if (name == "this") {
        return VarResolution{VarResolution::ThisVar, 0, 0, 0, nullptr};
    }
    if (name == "undefined") {
        return VarResolution{VarResolution::GlobalValue, 0, 0, 0, nullptr, TaggedValue::Undefined()};
    }
    auto cs_it = context_slots_.find(std::string(name));
    if (cs_it != context_slots_.end()) {
        if (with_object_stack_.empty()) {
            return VarResolution{VarResolution::ContextSlot, 0, 0, cs_it->second, nullptr};
        }
    }
    auto reg_it = scope_.find(std::string(name));
    if (reg_it != scope_.end()) {
        if (with_object_stack_.empty()) {
            return VarResolution{VarResolution::LocalReg, reg_it->second, 0, 0, nullptr};
        }
    }
    uint8_t depth = context_slots_.empty() ? 0 : 1;
    BytecodeEmitter* parent = parent_emitter_;
    while (parent != nullptr) {
        auto p_cs = parent->context_slots_.find(std::string(name));
        if (p_cs != parent->context_slots_.end()) {
            if (with_object_stack_.empty()) {
                return VarResolution{VarResolution::ContextSlot, 0, depth, p_cs->second, nullptr};
            }
        }
        if (!parent->context_slots_.empty()) {
            depth++;
        }
        parent = parent->parent_emitter_;
    }

    // Check if active module has this imported or local binding
    void* mod_ptr = current_module_;
    BytecodeEmitter* cur = this;
    while (!mod_ptr && cur->parent_emitter_) {
        cur = cur->parent_emitter_;
        mod_ptr = cur->current_module_;
    }
    if (mod_ptr) {
        auto* mod = reinterpret_cast<SourceTextModuleRecord*>(mod_ptr);
        auto imp_it = mod->ResolvedImports().find(std::string(name));
        if (imp_it != mod->ResolvedImports().end()) {
            if (imp_it->second.is_namespace) {
                return VarResolution{VarResolution::ImportedBinding, 0, 0, 0, nullptr, TaggedValue::Undefined(), imp_it->second.namespace_obj, ""};
            } else {
                return VarResolution{VarResolution::ImportedBinding, 0, 0, 0, nullptr, TaggedValue::Undefined(), imp_it->second.target_env, imp_it->second.target_property};
            }
        }
        if (mod->ModuleVariables().count(std::string(name))) {
            return VarResolution{VarResolution::ModuleLocal, 0, 0, 0, nullptr, TaggedValue::Undefined(), mod->GetEnvironment(), std::string(name)};
        }
    }

    JSFunction* fn = LookupFunction(name);
    if (fn != nullptr) {
        return VarResolution{VarResolution::GlobalOrFunction, 0, 0, 0, fn, TaggedValue::Undefined()};
    }
    if (Realm::Current()) {
        TaggedValue g_val = Realm::Current()->GetGlobalProperty(name);
        if (!g_val.IsUndefined()) {
            return VarResolution{VarResolution::GlobalValue, 0, 0, 0, nullptr, g_val};
        }
    }
    return VarResolution{VarResolution::GlobalProperty, 0, 0, 0, nullptr, TaggedValue::Undefined()};
}

JSString* BytecodeEmitter::InternString(std::string_view name) {
    if (parent_emitter_) return parent_emitter_->InternString(name);
    std::string s(name);
    auto it = interned_strings_.find(s);
    if (it != interned_strings_.end()) return it->second;
    JSString* str_obj = AllocateRuntime<JSString>(name);
    interned_strings_[s] = str_obj;
    return str_obj;
}

std::unique_ptr<BytecodeArray> BytecodeEmitter::Emit(ASTNode* root) {
    NoGCScope compilation;
    bytecode_ = std::make_unique<BytecodeArray>();
    scope_.clear();
    context_slots_.clear();
    register_in_use_.clear();
    max_registers_ = 0;
    next_feedback_slot_ = 0;

    if (auto* prog = dynamic_cast<Program*>(root)) {
        if (prog->IsStrict() || HasUseStrictDirective(prog->Statements())) {
            is_strict_ = true;
        }
    }

    ScanAndSetupContextSlots({}, root);

    if (!context_slots_.empty()) {
        bytecode_->EmitOpcode(Opcode::CreateFunctionContext);
        bytecode_->EmitU16(static_cast<uint16_t>(context_slots_.size()));
    }

    root->Accept(this);

    // If code does not end with Return or Halt, emit Return acc
    if (bytecode_->Code().empty() || 
        (bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Return) && 
         bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Halt))) {
        bytecode_->EmitOpcode(Opcode::Return);
    }

    bytecode_->SetStrict(is_strict_);
    bytecode_->SetRegisterCount(max_registers_);
    bytecode_->SetRegisterScope(scope_);
    bytecode_->SetContextSlots(context_slots_);
    return std::move(bytecode_);
}

std::unique_ptr<BytecodeArray> BytecodeEmitter::EmitFunction(FunctionDeclStmt* func) {
    NoGCScope compilation;
    bytecode_ = std::make_unique<BytecodeArray>();
    scope_.clear();
    context_slots_.clear();
    register_in_use_.clear();
    max_registers_ = 0;
    next_feedback_slot_ = 0;

    if (func->Body() && HasUseStrictDirective(func->Body()->Statements())) {
        is_strict_ = true;
    }
    is_async_ = func->IsAsync();

    formal_params_ = func->Params();
    has_complex_params_ = func->HasRest();
    for (const auto& d : func->ParamDefaults()) {
        if (d) { has_complex_params_ = true; break; }
    }

    uint32_t param_count = static_cast<uint32_t>(func->Params().size());
    bytecode_->SetParameterCount(param_count);

    const auto& defaults = func->ParamDefaults();
    ScanAndSetupContextSlots(func->Params(), func->Body(), &defaults);

    // Bind parameters to registers r0..r(param_count-1)
    for (uint32_t i = 0; i < param_count; ++i) {
        uint8_t reg = AllocateRegister();
        scope_[func->Params()[i]] = reg;
    }

    if (func->HasRest()) {
        uint8_t rest_reg = AllocateRegister();
        scope_[func->RestParam()] = rest_reg;
        bytecode_->EmitOpcode(Opcode::CreateRestArray);
        bytecode_->EmitU8(rest_reg);
        bytecode_->EmitU16(static_cast<uint16_t>(param_count));
    }

    bool has_arguments_param = false;
    for (const auto& p : func->Params()) {
        if (p == "arguments") {
            has_arguments_param = true;
            break;
        }
    }
    if (uses_arguments_ && !has_arguments_param && !context_slots_.count("arguments")) {
        uint8_t arg_reg = AllocateRegister();
        scope_["arguments"] = arg_reg;
    }

    if (!context_slots_.empty()) {
        bytecode_->EmitOpcode(Opcode::CreateFunctionContext);
        bytecode_->EmitU16(static_cast<uint16_t>(context_slots_.size()));

        for (uint32_t i = 0; i < param_count; ++i) {
            const auto& pname = func->Params()[i];
            auto cs_it = context_slots_.find(pname);
            if (cs_it != context_slots_.end()) {
                bytecode_->EmitOpcode(Opcode::Ldar);
                bytecode_->EmitU8(scope_[pname]);
                bytecode_->EmitOpcode(Opcode::StaContextSlot);
                bytecode_->EmitU8(0);
                bytecode_->EmitU16(cs_it->second);
            }
        }
    }

    if (uses_arguments_ && !has_arguments_param) {
        uint8_t temp_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::CreateArguments);
        bytecode_->EmitU8(temp_reg);
        auto cs_it = context_slots_.find("arguments");
        if (cs_it != context_slots_.end()) {
            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(temp_reg);
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(0);
            bytecode_->EmitU16(cs_it->second);
        } else {
            bytecode_->EmitOpcode(Opcode::Mov);
            bytecode_->EmitU8(temp_reg);
            bytecode_->EmitU8(scope_["arguments"]);
        }
        FreeRegister(temp_reg);
    }

    for (const auto& p : func->Params()) {
        uninitialized_params_.insert(p);
    }

    for (size_t i = 0; i < defaults.size() && i < param_count; ++i) {
        if (defaults[i]) {
            uint8_t reg = scope_[func->Params()[i]];
            uint8_t undef_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(undef_reg);

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(reg);
            bytecode_->EmitOpcode(Opcode::TestStrictEqual);
            bytecode_->EmitU8(undef_reg);
            FreeRegister(undef_reg);

            Label skip_default;
            EmitJump(Opcode::JumpIfFalse, skip_default);
            defaults[i]->Accept(this);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(reg);

            auto cs_it = context_slots_.find(func->Params()[i]);
            if (cs_it != context_slots_.end()) {
                bytecode_->EmitOpcode(Opcode::StaContextSlot);
                bytecode_->EmitU8(0);
                bytecode_->EmitU16(cs_it->second);
            }
            Bind(skip_default);
        }
        uninitialized_params_.erase(func->Params()[i]);
    }
    uninitialized_params_.clear();

    func->Body()->Accept(this);

    if (bytecode_->Code().empty() || 
        (bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Return) && 
         bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Halt))) {
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
        bytecode_->EmitOpcode(Opcode::Return);
    }

    bytecode_->SetStrict(is_strict_);
    bytecode_->SetRegisterCount(max_registers_);
    bytecode_->SetRegisterScope(scope_);
    bytecode_->SetContextSlots(context_slots_);
    return std::move(bytecode_);
}

uint8_t BytecodeEmitter::AllocateRegister() {
    for (size_t i = 0; i < register_in_use_.size(); ++i) {
        if (!register_in_use_[i]) {
            register_in_use_[i] = true;
            return static_cast<uint8_t>(i);
        }
    }
    size_t idx = register_in_use_.size();
    assert(idx < 255 && "Virtual register exhaustion");
    register_in_use_.push_back(true);
    if (register_in_use_.size() > max_registers_) {
        max_registers_ = static_cast<uint8_t>(register_in_use_.size());
    }
    return static_cast<uint8_t>(idx);
}

uint8_t BytecodeEmitter::AllocateRegisterRange(uint8_t count) {
    if (count == 0) return 0;
    // Find contiguous range of free registers
    for (size_t i = 0; i + count <= register_in_use_.size(); ++i) {
        bool all_free = true;
        for (size_t j = 0; j < count; ++j) {
            if (register_in_use_[i + j]) {
                all_free = false;
                break;
            }
        }
        if (all_free) {
            for (size_t j = 0; j < count; ++j) {
                register_in_use_[i + j] = true;
            }
            return static_cast<uint8_t>(i);
        }
    }

    // Allocate at end
    size_t start = register_in_use_.size();
    assert(start + count <= 255 && "Virtual register exhaustion");
    for (size_t j = 0; j < count; ++j) {
        register_in_use_.push_back(true);
    }
    if (register_in_use_.size() > max_registers_) {
        max_registers_ = static_cast<uint8_t>(register_in_use_.size());
    }
    return static_cast<uint8_t>(start);
}

void BytecodeEmitter::FreeRegister(uint8_t reg) {
    assert(reg < register_in_use_.size());
    register_in_use_[reg] = false;
}

void BytecodeEmitter::FreeRegisterRange(uint8_t start, uint8_t count) {
    for (uint8_t i = 0; i < count; ++i) {
        FreeRegister(static_cast<uint8_t>(start + i));
    }
}

void BytecodeEmitter::Bind(Label& label) {
    label.target_offset = static_cast<int32_t>(bytecode_->CurrentOffset());
    for (size_t jump_pc : label.forward_jumps) {
        int32_t rel_offset = label.target_offset - static_cast<int32_t>(jump_pc + 4);
        bytecode_->PatchI32(jump_pc, rel_offset);
    }
    label.forward_jumps.clear();
}

void BytecodeEmitter::EmitJump(Opcode jump_op, Label& label) {
    bytecode_->EmitOpcode(jump_op);
    size_t patch_offset = bytecode_->CurrentOffset();
    if (label.target_offset != -1) {
        int32_t rel_offset = label.target_offset - static_cast<int32_t>(patch_offset + 4);
        bytecode_->EmitI32(rel_offset);
    } else {
        label.forward_jumps.push_back(patch_offset);
        bytecode_->EmitI32(0); // Placeholder
    }
}

void BytecodeEmitter::EmitTypeError(std::string_view message) {
    uint16_t msg_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("TypeError", message)));
    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(msg_idx);
    bytecode_->EmitOpcode(Opcode::Throw);
}

void BytecodeEmitter::VisitLiteral(LiteralExpr* node) {
    TaggedValue val = node->Value();
    if (val.IsSmi()) {
        bytecode_->EmitOpcode(Opcode::LdaSmi);
        bytecode_->EmitI32(val.AsSmi());
    } else if (val.IsBoolean()) {
        bytecode_->EmitOpcode(val.AsBoolean() ? Opcode::LdaTrue : Opcode::LdaFalse);
    } else if (val.IsUndefined()) {
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
    } else if (val.IsNull()) {
        bytecode_->EmitOpcode(Opcode::LdaNull);
    } else {
        uint16_t idx = bytecode_->AddConstant(val);
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(idx);
    }
}

JSFunction* BytecodeEmitter::LookupFunction(std::string_view name) {
    auto it = functions_.find(std::string(name));
    if (it != functions_.end()) {
        return it->second;
    }
    if (parent_emitter_) {
        return parent_emitter_->LookupFunction(name);
    }
    return nullptr;
}

void BytecodeEmitter::VisitIdentifier(IdentifierExpr* node) {
    auto res = ResolveVariable(node->Name());
    if (res.kind == VarResolution::ThisVar) {
        bytecode_->EmitOpcode(Opcode::LdaThis);
        return;
    }
    if (res.kind == VarResolution::LocalReg) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res.reg);
        return;
    }
    if (res.kind == VarResolution::ContextSlot) {
        if (res.depth == 0) {
            bytecode_->EmitOpcode(Opcode::LdaCurrentContextSlot);
            bytecode_->EmitU16(res.slot);
            return;
        }
        bytecode_->EmitOpcode(Opcode::LdaContextSlot);
        bytecode_->EmitU8(res.depth);
        bytecode_->EmitU16(res.slot);
        return;
    }
    if (res.kind == VarResolution::GlobalOrFunction) {
        uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.fn));
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(const_idx);
        return;
    }
    if (res.kind == VarResolution::GlobalValue) {
        if (res.global_val.IsUndefined()) {
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            return;
        }
        uint16_t const_idx = bytecode_->AddConstant(res.global_val);
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(const_idx);
        return;
    }
    if (res.kind == VarResolution::ImportedBinding) {
        if (res.property_name.empty()) {
            uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(const_idx);
            return;
        } else {
            uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
            uint8_t obj_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(obj_const);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(obj_reg);

            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
            uint16_t slot = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::LdaNamed);
            bytecode_->EmitU8(obj_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);
            FreeRegister(obj_reg);
            return;
        }
    }
    if (res.kind == VarResolution::ModuleLocal) {
        uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
        uint8_t obj_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(obj_const);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(obj_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);
        FreeRegister(obj_reg);
        return;
    }

    if (res.kind == VarResolution::GlobalProperty || res.kind == VarResolution::NotFound) {
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Name())));
        bytecode_->EmitOpcode(Opcode::LdaGlobal);
        bytecode_->EmitU16(name_idx);
        return;
    }

    assert(false && "Undeclared identifier in scope");
}

void BytecodeEmitter::VisitUnary(UnaryExpr* node) {
    if (node->Op() == UnaryOp::TypeOf) {
        if (auto* id = dynamic_cast<IdentifierExpr*>(node->GetExpr())) {
            auto res = ResolveVariable(id->Name());
            if (res.kind == VarResolution::GlobalProperty || res.kind == VarResolution::NotFound) {
                uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(id->Name())));
                bytecode_->EmitOpcode(Opcode::TypeOfGlobal);
                bytecode_->EmitU16(name_idx);
                return;
            }
        }
    }
    if (node->Op() == UnaryOp::Delete) {
        if (auto* mem = dynamic_cast<PropertyAccessExpr*>(node->GetExpr())) {
            if (auto* id = dynamic_cast<IdentifierExpr*>(mem->Object())) {
                if (id->Name() == "super") {
                    uint16_t msg_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", "Unsupported reference to 'super'")));
                    bytecode_->EmitOpcode(Opcode::LdaConstant);
                    bytecode_->EmitU16(msg_idx);
                    bytecode_->EmitOpcode(Opcode::Throw);
                    return;
                }
            }
            mem->Object()->Accept(this);
            uint8_t obj_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(obj_reg);
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(mem->Property())));
            bytecode_->EmitOpcode(Opcode::DeleteNamed);
            bytecode_->EmitU8(obj_reg);
            bytecode_->EmitU16(name_idx);
            FreeRegister(obj_reg);
            return;
        }
        if (auto* idx = dynamic_cast<IndexAccessExpr*>(node->GetExpr())) {
            if (auto* id = dynamic_cast<IdentifierExpr*>(idx->Object())) {
                if (id->Name() == "super") {
                    uint16_t msg_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(AllocateRuntime<JSError>("ReferenceError", "Unsupported reference to 'super'")));
                    bytecode_->EmitOpcode(Opcode::LdaConstant);
                    bytecode_->EmitU16(msg_idx);
                    bytecode_->EmitOpcode(Opcode::Throw);
                    return;
                }
            }
            idx->Object()->Accept(this);
            uint8_t obj_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(obj_reg);
            idx->Index()->Accept(this);
            uint8_t key_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(key_reg);
            bytecode_->EmitOpcode(Opcode::DeleteKeyed);
            bytecode_->EmitU8(obj_reg);
            bytecode_->EmitU8(key_reg);
            FreeRegister(key_reg);
            FreeRegister(obj_reg);
            return;
        }
        if (auto* id = dynamic_cast<IdentifierExpr*>(node->GetExpr())) {
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(id->Name())));
            bytecode_->EmitOpcode(Opcode::DeleteGlobal);
            bytecode_->EmitU16(name_idx);
            return;
        }
        node->GetExpr()->Accept(this);
        bytecode_->EmitOpcode(Opcode::LdaTrue);
        return;
    }

    node->GetExpr()->Accept(this);
    switch (node->Op()) {
        case UnaryOp::LogicalNot:
            bytecode_->EmitOpcode(Opcode::LogicalNot);
            break;
        case UnaryOp::Negate:
            bytecode_->EmitOpcode(Opcode::Negate);
            break;
        case UnaryOp::BitwiseNot:
            bytecode_->EmitOpcode(Opcode::BitwiseNot);
            break;
        case UnaryOp::Plus:
            bytecode_->EmitOpcode(Opcode::ToNumber);
            break;
        case UnaryOp::TypeOf:
            bytecode_->EmitOpcode(Opcode::TypeOf);
            break;
        case UnaryOp::Void:
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            break;
        case UnaryOp::Delete:
            break;
    }
}

void BytecodeEmitter::VisitAssign(AssignExpr* node) {
    if (IsConstBinding(node->Target())) {
        node->Value()->Accept(this);
        EmitTypeError("Assignment to constant variable.");
        return;
    }
    if (IsNFEBinding(node->Target())) {
        node->Value()->Accept(this);
        if (is_strict_) {
            EmitTypeError("Assignment to constant variable.");
        }
        return;
    }
    node->Value()->Accept(this);
    auto res = ResolveVariable(node->Target());
    if (res.kind == VarResolution::ImportedBinding) {
        throw std::runtime_error("TypeError: Assignment to constant variable or imported binding '" + node->Target() + "'");
        return;
    }
    if (res.kind == VarResolution::LocalReg) {
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(res.reg);
        SyncAccumulatorToArguments(node->Target());
        return;
    }
    if (res.kind == VarResolution::ContextSlot) {
        if (res.depth == 0) {
            bytecode_->EmitOpcode(Opcode::StaCurrentContextSlot);
            bytecode_->EmitU16(res.slot);
        } else {
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(res.depth);
            bytecode_->EmitU16(res.slot);
        }
        SyncAccumulatorToArguments(node->Target());
        return;
    }
    if (res.kind == VarResolution::ModuleLocal) {
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);

        uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
        uint8_t env_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(obj_const);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(env_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
        uint16_t slot = next_feedback_slot_++;

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(env_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);

        FreeRegister(env_reg);
        FreeRegister(val_reg);
        return;
    }
    if (res.kind == VarResolution::GlobalProperty || res.kind == VarResolution::NotFound) {
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Target())));
        bytecode_->EmitOpcode(Opcode::StaGlobal);
        bytecode_->EmitU16(name_idx);
        return;
    }
    assert(false && "Assignment to undeclared variable");
}

void BytecodeEmitter::VisitArrayDestructureAssign(ArrayDestructureAssignExpr* node) {
    node->Value()->Accept(this);
    uint8_t rhs_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(rhs_reg);

    for (size_t i = 0; i < node->Names().size(); ++i) {
        const std::string& name = node->Names()[i];
        if (IsConstBinding(name)) {
            EmitTypeError("Assignment to constant variable.");
            return;
        }
        uint8_t idx_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaSmi);
        bytecode_->EmitI32(static_cast<int32_t>(i));
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(idx_reg);

        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaKeyed);
        bytecode_->EmitU8(rhs_reg);
        bytecode_->EmitU8(idx_reg);
        bytecode_->EmitU16(slot);
        FreeRegister(idx_reg);

        auto res = ResolveVariable(name);
        if (res.kind == VarResolution::LocalReg) {
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(res.reg);
        } else if (res.kind == VarResolution::ContextSlot) {
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(res.depth);
            bytecode_->EmitU16(res.slot);
        } else if (res.kind == VarResolution::ModuleLocal) {
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);

            uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
            uint8_t env_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(obj_const);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(env_reg);

            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
            uint16_t m_slot = next_feedback_slot_++;

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::StaNamed);
            bytecode_->EmitU8(env_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(m_slot);

            FreeRegister(env_reg);
            FreeRegister(val_reg);
        }
    }

    bytecode_->EmitOpcode(Opcode::Ldar);
    bytecode_->EmitU8(rhs_reg);
    FreeRegister(rhs_reg);
}

void BytecodeEmitter::VisitUpdate(UpdateExpr* node) {
    if (IsConstBinding(node->Name()) || (is_strict_ && IsNFEBinding(node->Name()))) {
        EmitTypeError("Assignment to constant variable.");
        return;
    }
    auto res = ResolveVariable(node->Name());
    if (res.kind == VarResolution::ImportedBinding) {
        throw std::runtime_error("TypeError: Assignment to constant variable or imported binding '" + node->Name() + "'");
        return;
    }

    if (res.kind == VarResolution::LocalReg) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res.reg);
    } else if (res.kind == VarResolution::ContextSlot) {
        bytecode_->EmitOpcode(Opcode::LdaContextSlot);
        bytecode_->EmitU8(res.depth);
        bytecode_->EmitU16(res.slot);
    } else if (res.kind == VarResolution::ModuleLocal) {
        uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
        uint8_t obj_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(obj_const);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(obj_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);
        FreeRegister(obj_reg);
    } else if (res.kind == VarResolution::GlobalProperty || res.kind == VarResolution::NotFound) {
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Name())));
        bytecode_->EmitOpcode(Opcode::LdaGlobal);
        bytecode_->EmitU16(name_idx);
    } else {
        assert(false && "Update of undeclared variable");
    }

    bytecode_->EmitOpcode(Opcode::ToNumeric);

    uint8_t old_reg = 0;
    if (!node->IsPrefix()) {
        old_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(old_reg);
    }

    if (node->Op() == UpdateOp::Increment) {
        bytecode_->EmitOpcode(Opcode::Inc);
    } else {
        bytecode_->EmitOpcode(Opcode::Dec);
    }

    if (res.kind == VarResolution::LocalReg) {
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(res.reg);
    } else if (res.kind == VarResolution::ContextSlot) {
        bytecode_->EmitOpcode(Opcode::StaContextSlot);
        bytecode_->EmitU8(res.depth);
        bytecode_->EmitU16(res.slot);
    } else if (res.kind == VarResolution::ModuleLocal) {
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);

        uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
        uint8_t env_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(obj_const);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(env_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
        uint16_t slot = next_feedback_slot_++;

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(env_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);

        FreeRegister(env_reg);
        FreeRegister(val_reg);
    } else if (res.kind == VarResolution::GlobalProperty || res.kind == VarResolution::NotFound) {
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Name())));
        bytecode_->EmitOpcode(Opcode::StaGlobal);
        bytecode_->EmitU16(name_idx);
    }

    SyncAccumulatorToArguments(node->Name());

    if (!node->IsPrefix()) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(old_reg);
        FreeRegister(old_reg);
    }
}

void BytecodeEmitter::VisitPropertyAccess(PropertyAccessExpr* node) {
    JSObject* sp = LookupSuperProto();
    if (auto* id = dynamic_cast<IdentifierExpr*>(node->Object()); id && id->Name() == "super" && sp) {
        uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(const_idx);
    } else {
        node->Object()->Accept(this);
    }
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    auto* s = InternString(node->Property());
    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
    uint16_t slot = next_feedback_slot_++;

    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(slot);

    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitPropertyAssign(PropertyAssignExpr* node) {
    // 1. Evaluate object
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    // 2. Evaluate value
    node->Value()->Accept(this);

    // 3. Emit StaPrivate / StaNamed (acc -> obj.prop)
    std::string prop = node->Property();
    if (prop.rfind("__private__", 0) == 0) {
        std::string raw = prop.substr(11);
        auto* s = InternString(LookupPrivateName(raw));
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
        bytecode_->EmitOpcode(Opcode::StaPrivate);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        FreeRegister(obj_reg);
        return;
    }
    auto* s = InternString(prop);
    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
    uint16_t slot = next_feedback_slot_++;

    bytecode_->EmitOpcode(Opcode::StaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(slot);

    FreeRegister(obj_reg);
}

void BytecodeEmitter::EmitCallArguments(const std::vector<std::unique_ptr<Expr>>& args,
                                        bool& out_has_spread,
                                        uint8_t& out_arr_reg,
                                        uint8_t& out_args_start,
                                        uint8_t& out_arg_count) {
    out_has_spread = false;
    for (const auto& arg : args) {
        if (dynamic_cast<SpreadExpr*>(arg.get())) {
            out_has_spread = true;
            break;
        }
    }
    if (out_has_spread) {
        out_arr_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::CreateArray);
        bytecode_->EmitU8(0);
        bytecode_->EmitU16(0);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(out_arr_reg);

        for (const auto& arg : args) {
            if (auto* sp = dynamic_cast<SpreadExpr*>(arg.get())) {
                sp->GetExpr()->Accept(this);
                uint8_t src_reg = AllocateRegister();
                bytecode_->EmitOpcode(Opcode::Star);
                bytecode_->EmitU8(src_reg);
                bytecode_->EmitOpcode(Opcode::ArraySpread);
                bytecode_->EmitU8(out_arr_reg);
                bytecode_->EmitU8(src_reg);
                FreeRegister(src_reg);
            } else {
                arg->Accept(this);
                uint8_t val_reg = AllocateRegister();
                bytecode_->EmitOpcode(Opcode::Star);
                bytecode_->EmitU8(val_reg);
                bytecode_->EmitOpcode(Opcode::ArrayPush);
                bytecode_->EmitU8(out_arr_reg);
                bytecode_->EmitU8(val_reg);
                FreeRegister(val_reg);
            }
        }
    } else {
        out_arg_count = static_cast<uint8_t>(args.size());
        out_args_start = AllocateRegisterRange(out_arg_count);
        for (uint8_t i = 0; i < out_arg_count; ++i) {
            args[i]->Accept(this);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(static_cast<uint8_t>(out_args_start + i));
        }
    }
}

void BytecodeEmitter::CleanupCallArguments(bool has_spread, uint8_t arr_reg, uint8_t args_start, uint8_t arg_count) {
    if (has_spread) {
        FreeRegister(arr_reg);
    } else {
        FreeRegisterRange(args_start, arg_count);
    }
}

void BytecodeEmitter::VisitCall(CallExpr* node) {
    if (auto* prop = dynamic_cast<PropertyAccessExpr*>(node->Callee())) {
        uint8_t this_reg = AllocateRegister();
        if (auto* id = dynamic_cast<IdentifierExpr*>(prop->Object()); id && id->Name() == "super") {
            bytecode_->EmitOpcode(Opcode::LdaThis);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);

            JSObject* sp = LookupSuperProto();
            if (sp) {
                uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
                bytecode_->EmitOpcode(Opcode::LdaConstant);
                bytecode_->EmitU16(const_idx);
            } else {
                prop->Object()->Accept(this);
            }
            uint8_t super_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(super_reg);

            auto* s = InternString(prop->Property());
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
            uint16_t slot = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::LdaNamed);
            bytecode_->EmitU8(super_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);

            uint8_t callee_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(callee_reg);

            bool has_spread = false;
            uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
            EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

            uint16_t call_slot = next_feedback_slot_++;
            if (has_spread) {
                bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
                bytecode_->EmitU8(callee_reg);
                bytecode_->EmitU8(this_reg);
                bytecode_->EmitU8(arr_reg);
                bytecode_->EmitU16(call_slot);
            } else {
                bytecode_->EmitOpcode(Opcode::CallMethod);
                bytecode_->EmitU8(callee_reg);
                bytecode_->EmitU8(this_reg);
                bytecode_->EmitU8(args_start);
                bytecode_->EmitU8(arg_count);
                bytecode_->EmitU16(call_slot);
            }

            CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
            FreeRegister(callee_reg);
            FreeRegister(super_reg);
            FreeRegister(this_reg);
            return;
        }

        // 1. Evaluate receiver object
        prop->Object()->Accept(this);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(this_reg);

        // 2. Load property from this_reg into callee_reg
        auto* s = InternString(prop->Property());
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(this_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        // 3. Evaluate arguments into contiguous registers or spread array
        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        // 4. Emit CallMethod / CallMethodWithSpread
        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);
        return;
    }

    if (auto* idx = dynamic_cast<IndexAccessExpr*>(node->Callee())) {
        uint8_t this_reg = AllocateRegister();
        uint8_t obj_reg = 0;
        bool is_super = false;
        if (auto* id = dynamic_cast<IdentifierExpr*>(idx->Object()); id && id->Name() == "super") {
            is_super = true;
            bytecode_->EmitOpcode(Opcode::LdaThis);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);

            JSObject* sp = LookupSuperProto();
            if (sp) {
                uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
                bytecode_->EmitOpcode(Opcode::LdaConstant);
                bytecode_->EmitU16(const_idx);
            } else {
                idx->Object()->Accept(this);
            }
            obj_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(obj_reg);
        } else {
            idx->Object()->Accept(this);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);
            obj_reg = this_reg;
        }

        // 2. Evaluate key
        idx->Index()->Accept(this);
        uint8_t key_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(key_reg);

        // 3. Load keyed property
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(slot);

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        if (is_super) {
            FreeRegister(obj_reg);
        }

        // 4. Evaluate arguments
        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        // 5. Emit CallMethod / CallMethodWithSpread
        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(key_reg);
        FreeRegister(this_reg);
        return;
    }

    if (auto* priv = dynamic_cast<PrivateAccessExpr*>(node->Callee())) {
        uint8_t this_reg = AllocateRegister();
        priv->Object()->Accept(this);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(this_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(LookupPrivateName(priv->Name()))));
        bytecode_->EmitOpcode(Opcode::LdaPrivate);
        bytecode_->EmitU8(this_reg);
        bytecode_->EmitU16(name_idx);

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);
        return;
    }

    if (auto* id = dynamic_cast<IdentifierExpr*>(node->Callee()); id && id->Name() == "super") {
        TaggedValue s_ctor = LookupSuperCtor();
        if (!s_ctor.IsUndefined()) {
            uint16_t c_idx = bytecode_->AddConstant(s_ctor);
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(c_idx);
        } else {
            node->Callee()->Accept(this);
        }
        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        uint8_t arg_count = static_cast<uint8_t>(node->Args().size());
        uint8_t args_start = AllocateRegisterRange(arg_count);
        for (uint8_t i = 0; i < arg_count; ++i) {
            node->Args()[i]->Accept(this);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(static_cast<uint8_t>(args_start + i));
        }

        uint16_t call_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::CallSuper);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(args_start);
        bytecode_->EmitU8(arg_count);
        bytecode_->EmitU16(call_slot);

        FreeRegisterRange(args_start, arg_count);
        FreeRegister(callee_reg);

        bytecode_->EmitOpcode(Opcode::LdaThis);
        return;
    }

    // 1. Evaluate callee
    node->Callee()->Accept(this);
    uint8_t callee_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(callee_reg);

    bool is_direct_eval = false;
    if (auto* id = dynamic_cast<IdentifierExpr*>(node->Callee())) {
        if (id->Name() == "eval") {
            is_direct_eval = true;
        }
    }

    // 2. Evaluate arguments into contiguous registers or spread array
    bool has_spread = false;
    uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
    EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

    // 3. Emit Call / CallDirectEval / CallWithSpread
    uint16_t slot = next_feedback_slot_++;
    if (has_spread) {
        bytecode_->EmitOpcode(Opcode::CallWithSpread);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(arr_reg);
        bytecode_->EmitU16(slot);
    } else if (is_direct_eval) {
        bytecode_->EmitOpcode(Opcode::CallDirectEval);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(args_start);
        bytecode_->EmitU8(arg_count);
        bytecode_->EmitU16(slot);
    } else {
        bytecode_->EmitOpcode(Opcode::Call);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(args_start);
        bytecode_->EmitU8(arg_count);
        bytecode_->EmitU16(slot);
    }

    CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
    FreeRegister(callee_reg);
}

void BytecodeEmitter::VisitObjectLiteral(ObjectLiteralExpr* node) {
    bytecode_->EmitOpcode(Opcode::CreateObject);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    for (const auto& prop : node->Properties()) {
        if (prop.computed_key != nullptr) {
            // Evaluates computed property key expression
            prop.computed_key->Accept(this);
            uint8_t key_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(key_reg);

            // Evaluates value expression
            prop.value->Accept(this);
            if (prop.is_getter) {
                bytecode_->EmitOpcode(Opcode::DefineGetterKeyed);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU8(key_reg);
            } else if (prop.is_setter) {
                bytecode_->EmitOpcode(Opcode::DefineSetterKeyed);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU8(key_reg);
            } else {
                uint16_t slot = next_feedback_slot_++;
                bytecode_->EmitOpcode(Opcode::StaKeyed);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU8(key_reg);
                bytecode_->EmitU16(slot);
            }
            FreeRegister(key_reg);
        } else if (dynamic_cast<SpreadExpr*>(prop.value.get()) != nullptr) {
            Expr* target_expr = dynamic_cast<SpreadExpr*>(prop.value.get()) ? dynamic_cast<SpreadExpr*>(prop.value.get())->GetExpr() : prop.value.get();
            target_expr->Accept(this);
            uint8_t src_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(src_reg);
            bytecode_->EmitOpcode(Opcode::ObjectSpread);
            bytecode_->EmitU8(obj_reg);
            bytecode_->EmitU8(src_reg);
            FreeRegister(src_reg);
        } else {
            prop.value->Accept(this);
            auto* s = InternString(prop.key);
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
            if (prop.is_getter) {
                bytecode_->EmitOpcode(Opcode::DefineGetter);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU16(name_idx);
            } else if (prop.is_setter) {
                bytecode_->EmitOpcode(Opcode::DefineSetter);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU16(name_idx);
            } else {
                uint16_t slot = next_feedback_slot_++;
                bytecode_->EmitOpcode(Opcode::StaNamed);
                bytecode_->EmitU8(obj_reg);
                bytecode_->EmitU16(name_idx);
                bytecode_->EmitU16(slot);
            }
        }
    }

    bytecode_->EmitOpcode(Opcode::Ldar);
    bytecode_->EmitU8(obj_reg);
    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitArrayLiteral(ArrayLiteralExpr* node) {
    bool has_spread = false;
    for (const auto& el : node->Elements()) {
        if (el && dynamic_cast<SpreadExpr*>(el.get()) != nullptr) {
            has_spread = true;
            break;
        }
    }

    if (!has_spread) {
        if (node->Elements().empty()) {
            bytecode_->EmitOpcode(Opcode::CreateEmptyArrayLiteral);
            return;
        }
        uint8_t count = static_cast<uint8_t>(node->Elements().size());
        uint8_t args_start = AllocateRegisterRange(count);

        for (uint8_t i = 0; i < count; ++i) {
            if (node->Elements()[i]) {
                node->Elements()[i]->Accept(this);
            } else {
                bytecode_->EmitOpcode(Opcode::LdaEmpty);
            }
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(static_cast<uint8_t>(args_start + i));
        }

        bytecode_->EmitOpcode(Opcode::CreateArray);
        bytecode_->EmitU8(args_start);
        bytecode_->EmitU16(count);

        FreeRegisterRange(args_start, count);
        return;
    }

    uint8_t arr_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::CreateArray);
    bytecode_->EmitU8(0);
    bytecode_->EmitU16(0);
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(arr_reg);

    for (const auto& el : node->Elements()) {
        if (!el) {
            bytecode_->EmitOpcode(Opcode::LdaEmpty);
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::ArrayPush);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU8(val_reg);
            FreeRegister(val_reg);
        } else if (auto* sp = dynamic_cast<SpreadExpr*>(el.get())) {
            sp->GetExpr()->Accept(this);
            uint8_t src_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(src_reg);
            bytecode_->EmitOpcode(Opcode::ArraySpread);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU8(src_reg);
            FreeRegister(src_reg);
        } else {
            el->Accept(this);
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::ArrayPush);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU8(val_reg);
            FreeRegister(val_reg);
        }
    }

    bytecode_->EmitOpcode(Opcode::Ldar);
    bytecode_->EmitU8(arr_reg);
    FreeRegister(arr_reg);
}

void BytecodeEmitter::VisitIndexAccess(IndexAccessExpr* node) {
    JSObject* sp = LookupSuperProto();
    if (auto* id = dynamic_cast<IdentifierExpr*>(node->Object()); id && id->Name() == "super" && sp) {
        uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(const_idx);
    } else {
        node->Object()->Accept(this);
    }
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    node->Index()->Accept(this);
    uint8_t key_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(key_reg);

    uint16_t slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(key_reg);
    bytecode_->EmitU16(slot);

    FreeRegister(key_reg);
    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitIndexAssign(IndexAssignExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    node->Index()->Accept(this);
    uint8_t key_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(key_reg);

    node->Value()->Accept(this);

    uint16_t slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::StaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(key_reg);
    bytecode_->EmitU16(slot);

    FreeRegister(key_reg);
    FreeRegister(obj_reg);

    SyncArgumentsToIndex(node->Object(), node->Index());
}

void BytecodeEmitter::SyncAccumulatorToArguments(std::string_view param_name) {
    if (is_strict_ || !uses_arguments_ || has_complex_params_) return;
    for (size_t p_idx = 0; p_idx < formal_params_.size(); ++p_idx) {
        if (formal_params_[p_idx] == param_name) {
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);

            uint8_t args_reg = AllocateRegister();
            auto arg_reg_it = scope_.find("arguments");
            if (arg_reg_it != scope_.end()) {
                bytecode_->EmitOpcode(Opcode::Ldar);
                bytecode_->EmitU8(arg_reg_it->second);
            } else {
                auto cs_it = context_slots_.find("arguments");
                if (cs_it != context_slots_.end()) {
                    bytecode_->EmitOpcode(Opcode::LdaCurrentContextSlot);
                    bytecode_->EmitU16(cs_it->second);
                }
            }
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(args_reg);

            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(AllocateRuntime<JSString>(std::to_string(p_idx))));
            uint16_t slot = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::StaNamed);
            bytecode_->EmitU8(args_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(val_reg);

            FreeRegister(args_reg);
            FreeRegister(val_reg);
            break;
        }
    }
}

void BytecodeEmitter::SyncArgumentsToIndex(Expr* object, Expr* index) {
    if (is_strict_ || !uses_arguments_ || has_complex_params_) return;
    auto* id = dynamic_cast<IdentifierExpr*>(object);
    if (!id || id->Name() != "arguments") return;
    int32_t p_idx = -1;
    if (auto* lit = dynamic_cast<LiteralExpr*>(index)) {
        if (lit->Value().IsSmi()) {
            p_idx = lit->Value().AsSmi();
        } else if (lit->Value().IsHeapObject() && lit->Value().AsHeapObject()->IsString()) {
            try {
                p_idx = std::stoi(static_cast<JSString*>(lit->Value().AsHeapObject())->Value());
            } catch (...) {}
        }
    }
    if (p_idx >= 0 && p_idx < static_cast<int32_t>(formal_params_.size())) {
        const std::string& param_name = formal_params_[p_idx];
        auto res = ResolveVariable(param_name);
        if (res.kind == VarResolution::LocalReg) {
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(res.reg);
        } else if (res.kind == VarResolution::ContextSlot) {
            if (res.depth == 0) {
                bytecode_->EmitOpcode(Opcode::StaCurrentContextSlot);
                bytecode_->EmitU16(res.slot);
            } else {
                bytecode_->EmitOpcode(Opcode::StaContextSlot);
                bytecode_->EmitU8(res.depth);
                bytecode_->EmitU16(res.slot);
            }
        }
    }
}

void BytecodeEmitter::EmitBinaryOp(BinaryOp op, uint8_t rhs_reg) {
    uint16_t slot = next_feedback_slot_++;
    switch (op) {
        case BinaryOp::Add:
            bytecode_->EmitOpcode(Opcode::Add);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Sub:
            bytecode_->EmitOpcode(Opcode::Sub);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Mul:
            bytecode_->EmitOpcode(Opcode::Mul);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Div:
            bytecode_->EmitOpcode(Opcode::Div);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Mod:
            bytecode_->EmitOpcode(Opcode::Mod);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Exp:
            bytecode_->EmitOpcode(Opcode::Exp);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::BitwiseAnd:
            bytecode_->EmitOpcode(Opcode::BitwiseAnd);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::BitwiseOr:
            bytecode_->EmitOpcode(Opcode::BitwiseOr);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::BitwiseXor:
            bytecode_->EmitOpcode(Opcode::BitwiseXor);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftLeft:
            bytecode_->EmitOpcode(Opcode::ShiftLeft);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftRight:
            bytecode_->EmitOpcode(Opcode::ShiftRight);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftRightUnsigned:
            bytecode_->EmitOpcode(Opcode::ShiftRightUnsigned);
            bytecode_->EmitU8(rhs_reg);
            break;
        default:
            break;
    }
}

void BytecodeEmitter::VisitCompoundPropertyAssign(CompoundPropertyAssignExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Property())));
    uint16_t lda_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(lda_slot);

    if (node->Op() == BinaryOp::LogicalAnd) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfFalse, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::LogicalOr) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfTrue, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::NullishCoalescing) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfNotNullish, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else {
        uint8_t cur_val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(cur_val_reg);

        node->Rhs()->Accept(this);
        uint8_t rhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rhs_reg);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(cur_val_reg);

        EmitBinaryOp(node->Op(), rhs_reg);

        uint8_t res_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(res_reg);

        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(sta_slot);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res_reg);

        FreeRegister(res_reg);
        FreeRegister(rhs_reg);
        FreeRegister(cur_val_reg);
    }

    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitCompoundIndexAssign(CompoundIndexAssignExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    node->Index()->Accept(this);
    uint8_t key_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(key_reg);

    uint16_t lda_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(key_reg);
    bytecode_->EmitU16(lda_slot);

    if (node->Op() == BinaryOp::LogicalAnd) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfFalse, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::LogicalOr) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfTrue, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::NullishCoalescing) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfNotNullish, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(sta_slot);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else {
        uint8_t cur_val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(cur_val_reg);

        node->Rhs()->Accept(this);
        uint8_t rhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rhs_reg);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(cur_val_reg);

        EmitBinaryOp(node->Op(), rhs_reg);

        uint8_t res_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(res_reg);

        uint16_t sta_slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::StaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(sta_slot);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res_reg);

        FreeRegister(res_reg);
        FreeRegister(rhs_reg);
        FreeRegister(cur_val_reg);
    }

    FreeRegister(key_reg);
    FreeRegister(obj_reg);

    SyncArgumentsToIndex(node->Object(), node->Index());
}

void BytecodeEmitter::VisitConditional(ConditionalExpr* node) {
    node->Condition()->Accept(this);
    Label else_label;
    Label end_label;
    EmitJump(Opcode::JumpIfFalse, else_label);
    node->ThenBranch()->Accept(this);
    EmitJump(Opcode::Jump, end_label);
    Bind(else_label);
    node->ElseBranch()->Accept(this);
    Bind(end_label);
}

void BytecodeEmitter::VisitBinary(BinaryExpr* node) {
    if (node->Op() == BinaryOp::LogicalAnd) {
        node->Lhs()->Accept(this);
        Label short_circuit;
        EmitJump(Opcode::JumpIfFalse, short_circuit);
        node->Rhs()->Accept(this);
        Bind(short_circuit);
        return;
    }
    if (node->Op() == BinaryOp::LogicalOr) {
        node->Lhs()->Accept(this);
        Label short_circuit;
        EmitJump(Opcode::JumpIfTrue, short_circuit);
        node->Rhs()->Accept(this);
        Bind(short_circuit);
        return;
    }
    if (node->Op() == BinaryOp::NullishCoalescing) {
        node->Lhs()->Accept(this);
        Label short_circuit;
        EmitJump(Opcode::JumpIfNotNullish, short_circuit);
        node->Rhs()->Accept(this);
        Bind(short_circuit);
        return;
    }
    if (node->Op() == BinaryOp::Comma) {
        node->Lhs()->Accept(this);
        node->Rhs()->Accept(this);
        return;
    }
    if (node->Op() == BinaryOp::In) {
        if (auto* priv = dynamic_cast<PrivateIdentifierExpr*>(node->Lhs())) {
            node->Rhs()->Accept(this);
            std::string mangled = LookupPrivateName(priv->Name());
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(mangled)));
            bytecode_->EmitOpcode(Opcode::TestPrivateIn);
            bytecode_->EmitU16(name_idx);
            return;
        }
    }

    // Check for Smi immediate optimization on RHS
    if (auto* lit = dynamic_cast<LiteralExpr*>(node->Rhs())) {
        if (lit->Value().IsSmi()) {
            int32_t smi_val = lit->Value().AsSmi();
            switch (node->Op()) {
                case BinaryOp::Add: {
                    node->Lhs()->Accept(this);
                    uint16_t slot = next_feedback_slot_++;
                    bytecode_->EmitOpcode(Opcode::AddSmi);
                    bytecode_->EmitI32(smi_val);
                    bytecode_->EmitU16(slot);
                    return;
                }
                case BinaryOp::Sub: {
                    node->Lhs()->Accept(this);
                    uint16_t slot = next_feedback_slot_++;
                    bytecode_->EmitOpcode(Opcode::SubSmi);
                    bytecode_->EmitI32(smi_val);
                    bytecode_->EmitU16(slot);
                    return;
                }
                case BinaryOp::Mul: {
                    node->Lhs()->Accept(this);
                    uint16_t slot = next_feedback_slot_++;
                    bytecode_->EmitOpcode(Opcode::MulSmi);
                    bytecode_->EmitI32(smi_val);
                    bytecode_->EmitU16(slot);
                    return;
                }
                case BinaryOp::Div: {
                    node->Lhs()->Accept(this);
                    uint16_t slot = next_feedback_slot_++;
                    bytecode_->EmitOpcode(Opcode::DivSmi);
                    bytecode_->EmitI32(smi_val);
                    bytecode_->EmitU16(slot);
                    return;
                }
                case BinaryOp::Mod: {
                    node->Lhs()->Accept(this);
                    uint16_t slot = next_feedback_slot_++;
                    bytecode_->EmitOpcode(Opcode::ModSmi);
                    bytecode_->EmitI32(smi_val);
                    bytecode_->EmitU16(slot);
                    return;
                }
                case BinaryOp::BitwiseAnd: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::BitwiseAndSmi);
                    bytecode_->EmitI32(smi_val);
                    return;
                }
                case BinaryOp::BitwiseOr: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::BitwiseOrSmi);
                    bytecode_->EmitI32(smi_val);
                    return;
                }
                case BinaryOp::BitwiseXor: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::BitwiseXorSmi);
                    bytecode_->EmitI32(smi_val);
                    return;
                }
                case BinaryOp::ShiftLeft: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::ShiftLeftSmi);
                    bytecode_->EmitU8(static_cast<uint8_t>(smi_val & 0x1F));
                    return;
                }
                case BinaryOp::ShiftRight: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::ShiftRightSmi);
                    bytecode_->EmitU8(static_cast<uint8_t>(smi_val & 0x1F));
                    return;
                }
                case BinaryOp::ShiftRightUnsigned: {
                    node->Lhs()->Accept(this);
                    bytecode_->EmitOpcode(Opcode::ShiftRightUnsignedSmi);
                    bytecode_->EmitU8(static_cast<uint8_t>(smi_val & 0x1F));
                    return;
                }
                default:
                    break;
            }
        }
    }

    // 1. Evaluate LHS
    node->Lhs()->Accept(this);
    uint8_t lhs_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(lhs_reg);

    // 2. Evaluate RHS
    node->Rhs()->Accept(this);
    uint8_t rhs_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(rhs_reg);

    // 3. Load LHS back to acc
    bytecode_->EmitOpcode(Opcode::Ldar);
    bytecode_->EmitU8(lhs_reg);

    // 4. Perform operation
    uint16_t slot = next_feedback_slot_++;
    switch (node->Op()) {
        case BinaryOp::Add:
            bytecode_->EmitOpcode(Opcode::Add);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Sub:
            bytecode_->EmitOpcode(Opcode::Sub);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Mul:
            bytecode_->EmitOpcode(Opcode::Mul);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Div:
            bytecode_->EmitOpcode(Opcode::Div);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Mod:
            bytecode_->EmitOpcode(Opcode::Mod);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::Exp:
            bytecode_->EmitOpcode(Opcode::Exp);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitU16(slot);
            break;
        case BinaryOp::BitwiseAnd:
            bytecode_->EmitOpcode(Opcode::BitwiseAnd);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::BitwiseOr:
            bytecode_->EmitOpcode(Opcode::BitwiseOr);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::BitwiseXor:
            bytecode_->EmitOpcode(Opcode::BitwiseXor);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftLeft:
            bytecode_->EmitOpcode(Opcode::ShiftLeft);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftRight:
            bytecode_->EmitOpcode(Opcode::ShiftRight);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::ShiftRightUnsigned:
            bytecode_->EmitOpcode(Opcode::ShiftRightUnsigned);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::Equal:
            bytecode_->EmitOpcode(Opcode::TestEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::StrictEqual:
            bytecode_->EmitOpcode(Opcode::TestStrictEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::NotEqual:
            bytecode_->EmitOpcode(Opcode::TestNotEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::StrictNotEqual:
            bytecode_->EmitOpcode(Opcode::TestStrictNotEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
#if 0
            bytecode_->EmitOpcode(Opcode::TestEqual);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitOpcode(Opcode::LogicalNot);
            break;
        case BinaryOp::StrictNotEqual:
            bytecode_->EmitOpcode(Opcode::TestStrictEqual);
            bytecode_->EmitU8(rhs_reg);
            bytecode_->EmitOpcode(Opcode::LogicalNot);
            break;
#endif
        case BinaryOp::LessThan:
            bytecode_->EmitOpcode(Opcode::TestLessThan);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::GreaterThan:
            bytecode_->EmitOpcode(Opcode::TestGreaterThan);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::LessThanOrEqual:
            bytecode_->EmitOpcode(Opcode::TestLessThanOrEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::GreaterThanOrEqual:
            bytecode_->EmitOpcode(Opcode::TestGreaterThanOrEqual);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::InstanceOf:
            bytecode_->EmitOpcode(Opcode::TestInstanceOf);
            bytecode_->EmitU8(rhs_reg);
            break;
        case BinaryOp::In:
            bytecode_->EmitOpcode(Opcode::TestIn);
            bytecode_->EmitU8(rhs_reg);
            break;
    }

    FreeRegister(rhs_reg);
    FreeRegister(lhs_reg);
}

void BytecodeEmitter::VisitExprStmt(ExprStmt* node) {
    node->GetExpr()->Accept(this);
}

void BytecodeEmitter::VisitVarDecl(VarDeclStmt* node) {
    if (node->IsConst()) {
        const_bindings_.insert(node->Name());
    }
    if (node->IsLexical()) {
        bytecode_->AddLexicalName(node->Name());
        if (!lexical_scopes_.empty()) {
            lexical_scopes_.back().names.push_back(node->Name());
            auto it = scope_.find(node->Name());
            if (it != scope_.end()) {
                lexical_scopes_.back().shadowed_registers.push_back({node->Name(), it->second});
            }
        }
    }
    void* mod_ptr = current_module_;
    BytecodeEmitter* cur = this;
    while (!mod_ptr && cur->parent_emitter_) {
        cur = cur->parent_emitter_;
        mod_ptr = cur->current_module_;
    }
    if (mod_ptr) {
        auto* mod = reinterpret_cast<SourceTextModuleRecord*>(mod_ptr);
        if (mod->ModuleVariables().count(node->Name())) {
            if (node->Initializer()) {
                node->Initializer()->Accept(this);
            } else {
                bytecode_->EmitOpcode(Opcode::LdaUndefined);
            }
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);

            uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(mod->GetEnvironment()));
            uint8_t env_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(obj_const);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(env_reg);

            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Name())));
            uint16_t slot = next_feedback_slot_++;

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::StaNamed);
            bytecode_->EmitU8(env_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);

            FreeRegister(env_reg);
            FreeRegister(val_reg);
            return;
        }
    }

    auto cs_it = context_slots_.find(node->Name());
    if (cs_it != context_slots_.end()) {
        if (node->Initializer()) {
            node->Initializer()->Accept(this);
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(0);
            bytecode_->EmitU16(cs_it->second);
        } else if (!scope_.count(node->Name()) && node->Name() != "arguments") {
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(0);
            bytecode_->EmitU16(cs_it->second);
        }
    } else {
        auto it = scope_.find(node->Name());
        uint8_t reg;
        bool is_shadowing = node->IsLexical() && !lexical_scopes_.empty() && (it != scope_.end());
        if (it != scope_.end() && !is_shadowing) {
            reg = it->second;
            if (node->Initializer()) {
                node->Initializer()->Accept(this);
                bytecode_->EmitOpcode(Opcode::Star);
                bytecode_->EmitU8(reg);
            }
        } else {
            reg = AllocateRegister();
            scope_[node->Name()] = reg;
            if (node->Initializer()) {
                node->Initializer()->Accept(this);
            } else {
                bytecode_->EmitOpcode(Opcode::LdaUndefined);
            }
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(reg);
        }
    }
}

void BytecodeEmitter::VisitBlock(BlockStmt* node) {
    bool is_lex = node->IsLexicalScope();
    if (is_lex) {
        lexical_scopes_.push_back(LexicalScope{});
    }
    for (const auto& stmt : node->Statements()) {
        if (dynamic_cast<FunctionDeclStmt*>(stmt.get())) {
            stmt->Accept(this);
        }
    }
    for (const auto& stmt : node->Statements()) {
        if (!dynamic_cast<FunctionDeclStmt*>(stmt.get())) {
            stmt->Accept(this);
        }
    }
    if (is_lex && !lexical_scopes_.empty()) {
        auto popped = std::move(lexical_scopes_.back());
        lexical_scopes_.pop_back();
        for (const auto& name : popped.names) {
            auto it = scope_.find(name);
            if (it != scope_.end()) {
                FreeRegister(it->second);
                scope_.erase(it);
            }
            const_bindings_.erase(name);
        }
        for (const auto& [name, old_reg] : popped.shadowed_registers) {
            scope_[name] = old_reg;
        }
    }
}

void BytecodeEmitter::VisitIf(IfStmt* node) {
    node->Condition()->Accept(this);
    Label else_label;
    Label end_label;

    EmitJump(Opcode::JumpIfFalse, else_label);
    node->ThenBranch()->Accept(this);

    if (node->ElseBranch()) {
        EmitJump(Opcode::Jump, end_label);
        Bind(else_label);
        node->ElseBranch()->Accept(this);
        Bind(end_label);
    } else {
        Bind(else_label);
    }
}

void BytecodeEmitter::VisitWhile(WhileStmt* node) {
    auto labels = std::move(pending_labels_);
    pending_labels_.clear();

    Label loop_header;
    Label loop_exit;

    Bind(loop_header);
    node->Condition()->Accept(this);
    EmitJump(Opcode::JumpIfFalse, loop_exit);

    for (const auto& lbl : labels) {
        breakable_scopes_.push_back({BreakableScope::Kind::Loop, lbl, &loop_exit, &loop_header, try_stack_.size()});
    }
    breakable_scopes_.push_back({BreakableScope::Kind::Loop, "", &loop_exit, &loop_header, try_stack_.size()});

    node->Body()->Accept(this);

    breakable_scopes_.pop_back();
    for (size_t i = 0; i < labels.size(); ++i) {
        breakable_scopes_.pop_back();
    }

    EmitJump(Opcode::Jump, loop_header);
    Bind(loop_exit);
}

void BytecodeEmitter::VisitDoWhile(DoWhileStmt* node) {
    auto labels = std::move(pending_labels_);
    pending_labels_.clear();

    Label loop_header;
    Label loop_exit;
    Label cond_label;

    Bind(loop_header);
    for (const auto& lbl : labels) {
        breakable_scopes_.push_back({BreakableScope::Kind::Loop, lbl, &loop_exit, &cond_label, try_stack_.size()});
    }
    breakable_scopes_.push_back({BreakableScope::Kind::Loop, "", &loop_exit, &cond_label, try_stack_.size()});

    node->Body()->Accept(this);

    breakable_scopes_.pop_back();
    for (size_t i = 0; i < labels.size(); ++i) {
        breakable_scopes_.pop_back();
    }

    Bind(cond_label);
    node->Condition()->Accept(this);
    EmitJump(Opcode::JumpIfTrue, loop_header);
    Bind(loop_exit);
}

void BytecodeEmitter::VisitFor(ForStmt* node) {
    auto labels = std::move(pending_labels_);
    pending_labels_.clear();

    if (node->Init()) {
        node->Init()->Accept(this);
    }

    Label loop_header;
    Label loop_exit;
    Label continue_label;

    Bind(loop_header);
    if (node->Cond()) {
        node->Cond()->Accept(this);
        EmitJump(Opcode::JumpIfFalse, loop_exit);
    }

    for (const auto& lbl : labels) {
        breakable_scopes_.push_back({BreakableScope::Kind::Loop, lbl, &loop_exit, &continue_label, try_stack_.size()});
    }
    breakable_scopes_.push_back({BreakableScope::Kind::Loop, "", &loop_exit, &continue_label, try_stack_.size()});

    node->Body()->Accept(this);

    breakable_scopes_.pop_back();
    for (size_t i = 0; i < labels.size(); ++i) {
        breakable_scopes_.pop_back();
    }

    Bind(continue_label);
    if (node->Update()) {
        node->Update()->Accept(this);
    }

    EmitJump(Opcode::Jump, loop_header);
    Bind(loop_exit);
}

void BytecodeEmitter::UnwindTryStackTo(size_t target_depth) {
    if (try_stack_.size() <= target_depth) return;
    auto saved_stack = try_stack_;
    while (try_stack_.size() > target_depth) {
        TryContext top = try_stack_.back();
        try_stack_.pop_back();

        if (top.has_handler) {
            bytecode_->EmitOpcode(Opcode::PopExceptionHandler);
        }
        if (top.finally_block) {
            top.finally_block->Accept(this);
            if (!bytecode_->Code().empty() && bytecode_->Code().back() == static_cast<uint8_t>(Opcode::Return)) {
                break;
            }
        }
    }
    try_stack_ = std::move(saved_stack);
}

void BytecodeEmitter::VisitBreak(BreakStmt* node) {
    for (auto it = breakable_scopes_.rbegin(); it != breakable_scopes_.rend(); ++it) {
        if (node->Label().empty() || it->label == node->Label()) {
            if (it->break_label) {
                UnwindTryStackTo(it->try_depth);
                EmitJump(Opcode::Jump, *it->break_label);
                return;
            }
        }
    }
}

void BytecodeEmitter::VisitContinue(ContinueStmt* node) {
    for (auto it = breakable_scopes_.rbegin(); it != breakable_scopes_.rend(); ++it) {
        if (it->kind == BreakableScope::Kind::Loop) {
            if (node->Label().empty() || it->label == node->Label()) {
                if (it->continue_label) {
                    UnwindTryStackTo(it->try_depth);
                    EmitJump(Opcode::Jump, *it->continue_label);
                    return;
                }
            }
        }
    }
}

void BytecodeEmitter::VisitLabeled(LabeledStmt* node) {
    pending_labels_.push_back(node->Label());
    if (dynamic_cast<ForStmt*>(node->Body()) ||
        dynamic_cast<WhileStmt*>(node->Body()) ||
        dynamic_cast<DoWhileStmt*>(node->Body()) ||
        dynamic_cast<SwitchStmt*>(node->Body()) ||
        dynamic_cast<LabeledStmt*>(node->Body())) {
        node->Body()->Accept(this);
    } else {
        auto labels = std::move(pending_labels_);
        pending_labels_.clear();
        Label exit_label;
        for (const auto& lbl : labels) {
            breakable_scopes_.push_back({BreakableScope::Kind::Labeled, lbl, &exit_label, nullptr, try_stack_.size()});
        }
        node->Body()->Accept(this);
        for (size_t i = 0; i < labels.size(); ++i) {
            breakable_scopes_.pop_back();
        }
        Bind(exit_label);
    }
}

void BytecodeEmitter::VisitSwitch(SwitchStmt* node) {
    auto labels = std::move(pending_labels_);
    pending_labels_.clear();

    node->Discriminant()->Accept(this);
    uint8_t disc_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(disc_reg);

    const auto& cases = node->Cases();
    std::vector<Label> body_labels(cases.size());
    Label default_label;
    Label switch_exit;
    int default_idx = -1;

    for (size_t i = 0; i < cases.size(); ++i) {
        if (cases[i].test) {
            cases[i].test->Accept(this);
            uint8_t test_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(test_reg);

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(disc_reg);
            bytecode_->EmitOpcode(Opcode::TestStrictEqual);
            bytecode_->EmitU8(test_reg);
            FreeRegister(test_reg);

            EmitJump(Opcode::JumpIfTrue, body_labels[i]);
        } else {
            default_idx = static_cast<int>(i);
        }
    }

    if (default_idx != -1) {
        EmitJump(Opcode::Jump, default_label);
    } else {
        EmitJump(Opcode::Jump, switch_exit);
    }

    for (const auto& lbl : labels) {
        breakable_scopes_.push_back({BreakableScope::Kind::Switch, lbl, &switch_exit, nullptr, try_stack_.size()});
    }
    breakable_scopes_.push_back({BreakableScope::Kind::Switch, "", &switch_exit, nullptr, try_stack_.size()});

    for (size_t i = 0; i < cases.size(); ++i) {
        Bind(body_labels[i]);
        if (static_cast<int>(i) == default_idx) {
            Bind(default_label);
        }
        for (const auto& stmt : cases[i].statements) {
            stmt->Accept(this);
        }
    }

    breakable_scopes_.pop_back();
    for (size_t i = 0; i < labels.size(); ++i) {
        breakable_scopes_.pop_back();
    }

    Bind(switch_exit);
    FreeRegister(disc_reg);
}

void BytecodeEmitter::VisitDebugger(DebuggerStmt*) {
    bytecode_->EmitOpcode(Opcode::Debugger);
}

void BytecodeEmitter::VisitFunctionDecl(FunctionDeclStmt* node) {
    // 1. Allocate function object placeholder and register for recursive lookups
    auto* fn_obj = AllocateRuntime<JSFunction>(node->Name(), nullptr);
    if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
        fn_obj->SetPrototype(Realm::Current()->GetFunctionPrototype());
    }
    fn_obj->SetGenerator(node->IsGenerator());
    fn_obj->SetAsync(node->IsAsync());
    functions_[node->Name()] = fn_obj;

    // 2. Compile child routine
    BytecodeEmitter sub_emitter;
    sub_emitter.parent_emitter_ = this;
    auto fn_bc = sub_emitter.EmitFunction(node);

    // 3. Attach compiled bytecode
    std::shared_ptr<BytecodeArray> shared_bc = std::move(fn_bc);
    fn_obj->SetBytecode(shared_bc);
    for (auto& routine : sub_emitter.compiled_routines_) {
        compiled_routines_.push_back(std::move(routine));
    }

    // 4. Register in current scope and emit constant load / closure creation
    uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(fn_obj));
    auto cs_it = context_slots_.find(node->Name());
    if (cs_it != context_slots_.end()) {
        bytecode_->EmitOpcode(Opcode::CreateClosure);
        bytecode_->EmitU16(const_idx);
        bytecode_->EmitOpcode(Opcode::StaContextSlot);
        bytecode_->EmitU8(0);
        bytecode_->EmitU16(cs_it->second);
    } else {
        uint8_t fn_reg = AllocateRegister();
        scope_[node->Name()] = fn_reg;

        if (parent_emitter_ != nullptr || !context_slots_.empty()) {
            bytecode_->EmitOpcode(Opcode::CreateClosure);
            bytecode_->EmitU16(const_idx);
        } else {
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(const_idx);
        }
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(fn_reg);
    }
}

void BytecodeEmitter::VisitNew(NewExpr* node) {
    if (auto* id = dynamic_cast<IdentifierExpr*>(node->Callee())) {
        if (id->Name() == "RegExp" && node->Args().size() >= 1 && node->Args().size() <= 2) {
            auto* p_lit = dynamic_cast<LiteralExpr*>(node->Args()[0].get());
            LiteralExpr* f_lit = node->Args().size() == 2 ? dynamic_cast<LiteralExpr*>(node->Args()[1].get()) : nullptr;
            if (p_lit && p_lit->Value().IsHeapObject() && p_lit->Value().AsHeapObject()->IsString() &&
                (!f_lit || (f_lit->Value().IsHeapObject() && f_lit->Value().AsHeapObject()->IsString()))) {
                uint16_t pat_idx = bytecode_->AddConstant(p_lit->Value());
                TaggedValue flags_val = f_lit ? f_lit->Value() : TaggedValue::FromHeapObject(AllocateRuntime<JSString>(""));
                uint16_t flags_idx = bytecode_->AddConstant(flags_val);
                bytecode_->EmitOpcode(Opcode::CreateRegExpLiteral);
                bytecode_->EmitU16(pat_idx);
                bytecode_->EmitU16(flags_idx);
                return;
            }
        }
    }
    // 1. Evaluate callee constructor
    node->Callee()->Accept(this);
    uint8_t ctor_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(ctor_reg);

    // 2. Evaluate arguments into contiguous registers (or spread via Reflect.construct)
    bool has_spread = false;
    uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
    EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

    if (has_spread) {
        // Reflect.construct(ctor_reg, arr_reg)
        uint16_t refl_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("Reflect")));
        uint16_t cstr_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("construct")));
        bytecode_->EmitOpcode(Opcode::LdaGlobal);
        bytecode_->EmitU16(refl_idx);
        uint8_t refl_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(refl_reg);

        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(refl_reg);
        bytecode_->EmitU16(cstr_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        uint8_t cstr_fn_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(cstr_fn_reg);

        uint8_t c_args = AllocateRegisterRange(2);
        bytecode_->EmitOpcode(Opcode::Mov);
        bytecode_->EmitU8(ctor_reg);
        bytecode_->EmitU8(c_args);
        bytecode_->EmitOpcode(Opcode::Mov);
        bytecode_->EmitU8(arr_reg);
        bytecode_->EmitU8(static_cast<uint8_t>(c_args + 1));

        bytecode_->EmitOpcode(Opcode::CallMethod);
        bytecode_->EmitU8(cstr_fn_reg);
        bytecode_->EmitU8(refl_reg);
        bytecode_->EmitU8(c_args);
        bytecode_->EmitU8(2);
        bytecode_->EmitU16(next_feedback_slot_++);

        FreeRegisterRange(c_args, 2);
        FreeRegister(cstr_fn_reg);
        FreeRegister(refl_reg);
        CleanupCallArguments(true, arr_reg, 0, 0);
        FreeRegister(ctor_reg);
        return;
    }

    // 3. Emit Construct
    uint16_t slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::Construct);
    bytecode_->EmitU8(ctor_reg);
    bytecode_->EmitU8(args_start);
    bytecode_->EmitU8(arg_count);
    bytecode_->EmitU16(slot);

    CleanupCallArguments(false, 0, args_start, arg_count);
    FreeRegister(ctor_reg);
}

void BytecodeEmitter::VisitFunctionExpr(FunctionExpr* node) {
    auto* fn_obj = AllocateRuntime<JSFunction>(node->Name(), nullptr);
    if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
        fn_obj->SetPrototype(Realm::Current()->GetFunctionPrototype());
    }
    fn_obj->SetGenerator(node->IsGenerator());
    fn_obj->SetAsync(node->IsAsync());
    fn_obj->SetArrow(node->IsArrow());

    BytecodeEmitter sub_emitter;
    sub_emitter.parent_emitter_ = this;
    sub_emitter.is_strict_ = is_strict_ || (node->Body() && HasUseStrictDirective(node->Body()->Statements()));
    sub_emitter.is_async_ = node->IsAsync();
    sub_emitter.formal_params_ = node->Params();
    sub_emitter.has_complex_params_ = node->HasRest();
    for (const auto& d : node->ParamDefaults()) {
        if (d) { sub_emitter.has_complex_params_ = true; break; }
    }
    if (!node->Name().empty()) {
        sub_emitter.nfe_name_ = node->Name();
        sub_emitter.functions_[node->Name()] = fn_obj;
    }

    if (node->IsArrow()) {
        sub_emitter.super_proto_ = LookupSuperProto();
        auto super_fn_it = functions_.find("super");
        if (super_fn_it != functions_.end()) {
            sub_emitter.functions_["super"] = super_fn_it->second;
        } else if (parent_emitter_) {
            auto p_super = parent_emitter_->LookupFunction("super");
            if (p_super) sub_emitter.functions_["super"] = p_super;
        }
    }
    sub_emitter.bytecode_ = std::make_unique<BytecodeArray>();
    uint32_t param_count = static_cast<uint32_t>(node->Params().size());
    sub_emitter.bytecode_->SetParameterCount(param_count);

    const auto& defaults = node->ParamDefaults();
    sub_emitter.ScanAndSetupContextSlots(node->Params(), node->Body(), &defaults);

    for (uint32_t i = 0; i < param_count; ++i) {
        uint8_t reg = sub_emitter.AllocateRegister();
        sub_emitter.scope_[node->Params()[i]] = reg;
    }

    if (node->HasRest()) {
        uint8_t rest_reg = sub_emitter.AllocateRegister();
        sub_emitter.scope_[node->RestParam()] = rest_reg;
        sub_emitter.bytecode_->EmitOpcode(Opcode::CreateRestArray);
        sub_emitter.bytecode_->EmitU8(rest_reg);
        sub_emitter.bytecode_->EmitU16(static_cast<uint16_t>(param_count));
    }

    bool has_arguments_param = false;
    for (const auto& p : node->Params()) {
        if (p == "arguments") {
            has_arguments_param = true;
            break;
        }
    }
    if (!node->IsArrow() && sub_emitter.uses_arguments_ && !has_arguments_param && !sub_emitter.context_slots_.count("arguments")) {
        uint8_t arg_reg = sub_emitter.AllocateRegister();
        sub_emitter.scope_["arguments"] = arg_reg;
    }

    if (!sub_emitter.context_slots_.empty()) {
        sub_emitter.bytecode_->EmitOpcode(Opcode::CreateFunctionContext);
        sub_emitter.bytecode_->EmitU16(static_cast<uint16_t>(sub_emitter.context_slots_.size()));

        for (uint32_t i = 0; i < param_count; ++i) {
            const auto& pname = node->Params()[i];
            auto cs_it = sub_emitter.context_slots_.find(pname);
            if (cs_it != sub_emitter.context_slots_.end()) {
                sub_emitter.bytecode_->EmitOpcode(Opcode::Ldar);
                sub_emitter.bytecode_->EmitU8(sub_emitter.scope_[pname]);
                sub_emitter.bytecode_->EmitOpcode(Opcode::StaContextSlot);
                sub_emitter.bytecode_->EmitU8(0);
                sub_emitter.bytecode_->EmitU16(cs_it->second);
            }
        }
    }

    if (!node->IsArrow() && sub_emitter.uses_arguments_ && !has_arguments_param) {
        uint8_t temp_reg = sub_emitter.AllocateRegister();
        sub_emitter.bytecode_->EmitOpcode(Opcode::CreateArguments);
        sub_emitter.bytecode_->EmitU8(temp_reg);
        auto cs_it = sub_emitter.context_slots_.find("arguments");
        if (cs_it != sub_emitter.context_slots_.end()) {
            sub_emitter.bytecode_->EmitOpcode(Opcode::Ldar);
            sub_emitter.bytecode_->EmitU8(temp_reg);
            sub_emitter.bytecode_->EmitOpcode(Opcode::StaContextSlot);
            sub_emitter.bytecode_->EmitU8(0);
            sub_emitter.bytecode_->EmitU16(cs_it->second);
        } else {
            sub_emitter.bytecode_->EmitOpcode(Opcode::Mov);
            sub_emitter.bytecode_->EmitU8(temp_reg);
            sub_emitter.bytecode_->EmitU8(sub_emitter.scope_["arguments"]);
        }
        sub_emitter.FreeRegister(temp_reg);
    }

    for (const auto& p : node->Params()) {
        sub_emitter.uninitialized_params_.insert(p);
    }

    for (size_t i = 0; i < defaults.size() && i < param_count; ++i) {
        if (defaults[i]) {
            uint8_t reg = sub_emitter.scope_[node->Params()[i]];
            uint8_t undef_reg = sub_emitter.AllocateRegister();
            sub_emitter.bytecode_->EmitOpcode(Opcode::LdaUndefined);
            sub_emitter.bytecode_->EmitOpcode(Opcode::Star);
            sub_emitter.bytecode_->EmitU8(undef_reg);

            sub_emitter.bytecode_->EmitOpcode(Opcode::Ldar);
            sub_emitter.bytecode_->EmitU8(reg);
            sub_emitter.bytecode_->EmitOpcode(Opcode::TestStrictEqual);
            sub_emitter.bytecode_->EmitU8(undef_reg);
            sub_emitter.FreeRegister(undef_reg);

            Label skip_default;
            sub_emitter.EmitJump(Opcode::JumpIfFalse, skip_default);
            defaults[i]->Accept(&sub_emitter);
            sub_emitter.bytecode_->EmitOpcode(Opcode::Star);
            sub_emitter.bytecode_->EmitU8(reg);

            auto cs_it = sub_emitter.context_slots_.find(node->Params()[i]);
            if (cs_it != sub_emitter.context_slots_.end()) {
                sub_emitter.bytecode_->EmitOpcode(Opcode::StaContextSlot);
                sub_emitter.bytecode_->EmitU8(0);
                sub_emitter.bytecode_->EmitU16(cs_it->second);
            }

            sub_emitter.Bind(skip_default);
        }
        sub_emitter.uninitialized_params_.erase(node->Params()[i]);
    }
    sub_emitter.uninitialized_params_.clear();

    node->Body()->Accept(&sub_emitter);

    if (sub_emitter.bytecode_->Code().empty() || 
        (sub_emitter.bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Return) && 
         sub_emitter.bytecode_->Code().back() != static_cast<uint8_t>(Opcode::Halt))) {
        sub_emitter.bytecode_->EmitOpcode(Opcode::LdaUndefined);
        sub_emitter.bytecode_->EmitOpcode(Opcode::Return);
    }
    sub_emitter.bytecode_->SetStrict(sub_emitter.is_strict_);
    sub_emitter.bytecode_->SetRegisterCount(sub_emitter.max_registers_);
    sub_emitter.bytecode_->SetRegisterScope(sub_emitter.scope_);
    sub_emitter.bytecode_->SetContextSlots(sub_emitter.context_slots_);

    std::shared_ptr<BytecodeArray> shared_bc = std::move(sub_emitter.bytecode_);
    fn_obj->SetBytecode(shared_bc);
    for (auto& routine : sub_emitter.compiled_routines_) {
        compiled_routines_.push_back(std::move(routine));
    }

    uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(fn_obj));
    bytecode_->EmitOpcode(Opcode::CreateClosure);
    bytecode_->EmitU16(const_idx);
}

template <typename TClassNode>
JSFunction* BytecodeEmitter::EmitClassDefinition(TClassNode* node, ClassRuntimeInfo* out_info) {
    static uint32_t s_next_class_id = 0;
    uint32_t class_id = ++s_next_class_id;

    for (const auto& f : node->Fields()) {
        std::string fname = f.name;
        if (fname.rfind("__static__", 0) == 0) fname = fname.substr(10);
        if (!fname.empty() && fname[0] == '#') {
            std::string base = fname.substr(1);
            private_names_map_[base] = base + "$" + std::to_string(class_id);
        }
    }
    for (const auto& m : node->Methods()) {
        std::string mname = m->Name();
        if (mname.rfind("__static__", 0) == 0) mname = mname.substr(10);
        if (mname.rfind("__get__#", 0) == 0) {
            std::string base = mname.substr(8);
            private_names_map_[base] = base + "$" + std::to_string(class_id);
        } else if (mname.rfind("__set__#", 0) == 0) {
            std::string base = mname.substr(8);
            private_names_map_[base] = base + "$" + std::to_string(class_id);
        } else if (!mname.empty() && mname[0] == '#') {
            std::string base = mname.substr(1);
            private_names_map_[base] = base + "$" + std::to_string(class_id);
        }
    }

    FunctionDeclStmt* ctor_stmt = nullptr;
    for (const auto& m : node->Methods()) {
        if (m->Name() == "constructor") {
            ctor_stmt = m.get();
            break;
        }
    }

    std::unique_ptr<FunctionDeclStmt> default_ctor;
    if (!ctor_stmt) {
        default_ctor = std::make_unique<FunctionDeclStmt>(node->Name(), std::vector<std::string>{}, std::make_unique<BlockStmt>());
        ctor_stmt = default_ctor.get();
    }

    auto* ctor_fn = AllocateRuntime<JSFunction>(node->Name(), nullptr);
    if (!node->Name().empty()) {
        functions_[node->Name()] = ctor_fn;
    }

    Shape* proto_shape = Realm::Current() ? Realm::Current()->GetRootShape() : nullptr;
    if (!proto_shape && Interpreter::Current()) {
        proto_shape = Interpreter::Current()->GetRootShape();
    }
    if (!proto_shape) {
        static Shape fallback_root(0, nullptr, "", TaggedValue::Null());
        proto_shape = &fallback_root;
    }
    auto* proto_obj = AllocateRuntime<JSObject>(proto_shape);
    TaggedValue super_val = TaggedValue::Undefined();
    if (!node->SuperName().empty()) {
        if (node->SuperName() == "null") {
            proto_obj->SetPrototype(nullptr);
            if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
                ctor_fn->SetPrototype(Realm::Current()->GetFunctionPrototype());
            }
        } else {
            JSFunction* super_fn = LookupFunction(node->SuperName());
            if (super_fn) {
                super_val = TaggedValue::FromHeapObject(super_fn);
                proto_obj->SetPrototype(super_fn->GetOrCreateConstructorPrototype());
                ctor_fn->SetPrototype(super_fn);
            } else if (Realm::Current()) {
                TaggedValue g_val = Realm::Current()->GetGlobalProperty(node->SuperName());
                if (g_val.IsHeapObject() && g_val.AsHeapObject()->IsFunction()) {
                    super_val = g_val;
                    auto* ctor_obj = static_cast<JSObject*>(g_val.AsHeapObject());
                    TaggedValue p_val = ctor_obj->GetNamedProperty("prototype");
                    if (p_val.IsHeapObject() && p_val.AsHeapObject()->IsJSObject()) {
                        proto_obj->SetPrototype(static_cast<JSObject*>(p_val.AsHeapObject()));
                    }
                    ctor_fn->SetPrototype(ctor_obj);
                }
            }
        }
    } else if (Realm::Current() && Realm::Current()->GetObjectPrototype()) {
        proto_obj->SetPrototype(Realm::Current()->GetObjectPrototype());
    }
    uint32_t dummy_sid = 1;
    ctor_fn->SetConstructorPrototype(TaggedValue::FromHeapObject(proto_obj));
    ctor_fn->SetNamedProperty("prototype", TaggedValue::FromHeapObject(proto_obj), dummy_sid);
    ctor_fn->SetOwnPropertyAttributes("prototype", PropertyAttributes::None);
    proto_obj->SetNamedProperty("constructor", TaggedValue::FromHeapObject(ctor_fn), dummy_sid);
    proto_obj->SetOwnPropertyAttributes("constructor", PropertyAttributes::Writable | PropertyAttributes::Configurable);
    if (node->SuperName().empty() && Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
        ctor_fn->SetPrototype(Realm::Current()->GetFunctionPrototype());
    }

    std::vector<std::unique_ptr<Stmt>> inst_field_init_stmts;
    size_t ck_counter = 0;
    for (size_t fi = 0; fi < node->Fields().size(); ++fi) {
        const auto& f = node->Fields()[fi];
        std::string fname = f.name;
        bool is_static = f.is_static;
        if (fname.rfind("__static__", 0) == 0) {
            is_static = true;
            fname = fname.substr(10);
        }
        bool is_literal = (!f.initializer || dynamic_cast<LiteralExpr*>(f.initializer.get()) != nullptr);
        if (is_static) {
            if (!f.computed_key && is_literal) {
                TaggedValue init_val = f.initializer ? static_cast<LiteralExpr*>(f.initializer.get())->Value() : TaggedValue::Undefined();
                if (!fname.empty() && fname[0] == '#') {
                    std::string base = fname.substr(1);
                    std::string mangled = LookupPrivateName(base);
                    ctor_fn->SetNamedProperty("__private__" + mangled, init_val, dummy_sid);
                } else {
                    ctor_fn->SetNamedProperty(fname, init_val, dummy_sid);
                }
            } else if (out_info) {
                out_info->runtime_static_field_indices.push_back(fi);
            }
            continue;
        }

        // Instance field
        if (!f.computed_key && is_literal) {
            TaggedValue init_val = f.initializer ? static_cast<LiteralExpr*>(f.initializer.get())->Value() : TaggedValue::Undefined();
            if (!fname.empty() && fname[0] == '#') {
                std::string base = fname.substr(1);
                std::string mangled = LookupPrivateName(base);
                ctor_fn->AddInstanceField("#" + mangled, init_val);
            } else {
                ctor_fn->AddInstanceField(fname, init_val);
            }
        } else {
            std::unique_ptr<Expr> init_expr;
            if (f.initializer) {
                init_expr = std::move(const_cast<std::unique_ptr<Expr>&>(f.initializer));
            } else {
                init_expr = std::make_unique<LiteralExpr>(TaggedValue::Undefined());
            }

            if (f.computed_key && out_info) {
                if (!out_info->ck_bag) {
                    out_info->ck_bag = AllocateRuntime<JSObject>(proto_shape);
                }
                std::string slot_name = "k" + std::to_string(++ck_counter);
                out_info->computed_inst_keys.push_back({slot_name, f.computed_key.get()});
                auto bag_lit = std::make_unique<LiteralExpr>(TaggedValue::FromHeapObject(out_info->ck_bag));
                auto key_acc = std::make_unique<PropertyAccessExpr>(std::move(bag_lit), slot_name);
                auto assign = std::make_unique<IndexAssignExpr>(
                    std::make_unique<IdentifierExpr>("this"),
                    std::move(key_acc),
                    std::move(init_expr));
                inst_field_init_stmts.push_back(std::make_unique<ExprStmt>(std::move(assign)));
            } else {
                std::string assign_name = (!fname.empty() && fname[0] == '#')
                    ? ("__private__" + fname.substr(1)) : fname;
                auto assign = std::make_unique<PropertyAssignExpr>(
                    std::make_unique<IdentifierExpr>("this"),
                    assign_name,
                    std::move(init_expr));
                inst_field_init_stmts.push_back(std::make_unique<ExprStmt>(std::move(assign)));
            }
        }
    }

    if (!inst_field_init_stmts.empty() && ctor_stmt->Body()) {
        auto& stmts = ctor_stmt->Body()->Statements();
        size_t insert_pos = 0;
        if (!node->SuperName().empty()) {
            for (size_t si = 0; si < stmts.size(); ++si) {
                if (auto* es = dynamic_cast<ExprStmt*>(stmts[si].get())) {
                    if (auto* call = dynamic_cast<CallExpr*>(es->GetExpr())) {
                        if (auto* id = dynamic_cast<IdentifierExpr*>(call->Callee()); id && id->Name() == "super") {
                            insert_pos = si + 1;
                            break;
                        }
                    }
                }
            }
        }
        stmts.insert(stmts.begin() + static_cast<ptrdiff_t>(insert_pos),
                     std::make_move_iterator(inst_field_init_stmts.begin()),
                     std::make_move_iterator(inst_field_init_stmts.end()));
    }

    BytecodeEmitter sub_emitter;
    sub_emitter.parent_emitter_ = this;
    sub_emitter.private_names_map_ = this->private_names_map_;
    sub_emitter.is_strict_ = true;
    sub_emitter.super_proto_ = proto_obj->GetPrototype();
    sub_emitter.super_ctor_val_ = super_val;
    if (!node->SuperName().empty()) {
        JSFunction* super_fn = LookupFunction(node->SuperName());
        if (super_fn) sub_emitter.functions_["super"] = super_fn;
    }
    auto ctor_bc = sub_emitter.EmitFunction(ctor_stmt);
    std::shared_ptr<BytecodeArray> shared_ctor_bc = std::move(ctor_bc);
    ctor_fn->SetBytecode(shared_ctor_bc);
    for (auto& routine : sub_emitter.compiled_routines_) {
        compiled_routines_.push_back(std::move(routine));
    }

    uint32_t dummy_id = 1;
    for (const auto& m : node->Methods()) {
        if (m->Name() == "constructor") continue;
        auto* method_fn = AllocateRuntime<JSFunction>(m->Name(), nullptr);
        method_fn->SetIsMethod(true);
        if (m->IsAsync()) method_fn->SetAsync(true);
        if (m->IsGenerator()) method_fn->SetGenerator(true);
        if (Realm::Current() && Realm::Current()->GetFunctionPrototype()) {
            method_fn->SetPrototype(Realm::Current()->GetFunctionPrototype());
        }
        BytecodeEmitter m_emitter;
        m_emitter.parent_emitter_ = this;
        m_emitter.private_names_map_ = this->private_names_map_;
        m_emitter.is_strict_ = true;
        m_emitter.super_proto_ = proto_obj->GetPrototype();
        auto m_bc = m_emitter.EmitFunction(m.get());
        std::shared_ptr<BytecodeArray> shared_m_bc = std::move(m_bc);
        method_fn->SetBytecode(shared_m_bc);
        for (auto& routine : m_emitter.compiled_routines_) {
            compiled_routines_.push_back(std::move(routine));
        }

        if (m->Name() == "__static_block__") {
            if (out_info) {
                out_info->static_blocks.push_back(method_fn);
            }
            continue;
        }

        if (m->ComputedKey()) {
            if (out_info) {
                out_info->computed_methods.push_back({m.get(), method_fn});
            }
            continue;
        }

        std::string m_name = m->Name();
        bool is_static = false;
        if (m_name.rfind("__static__", 0) == 0) {
            is_static = true;
            m_name = m_name.substr(10);
        }
        JSObject* target_obj = is_static ? static_cast<JSObject*>(ctor_fn) : proto_obj;

        if (m_name.rfind("__get__#", 0) == 0) {
            std::string base = m_name.substr(8);
            std::string mangled = LookupPrivateName(base);
            target_obj->SetNamedProperty("__get__#" + mangled, TaggedValue::FromHeapObject(method_fn), dummy_id);
            if (!is_static) {
                ctor_fn->AddInstanceField("__get__#" + mangled, TaggedValue::FromHeapObject(method_fn), true);
            }
        } else if (m_name.rfind("__set__#", 0) == 0) {
            std::string base = m_name.substr(8);
            std::string mangled = LookupPrivateName(base);
            target_obj->SetNamedProperty("__set__#" + mangled, TaggedValue::FromHeapObject(method_fn), dummy_id);
            if (!is_static) {
                ctor_fn->AddInstanceField("__set__#" + mangled, TaggedValue::FromHeapObject(method_fn), true);
            }
        } else if (m_name.size() > 0 && m_name[0] == '#') {
            std::string base = m_name.substr(1);
            std::string mangled = LookupPrivateName(base);
            if (is_static) {
                ctor_fn->SetNamedProperty("__private__" + mangled, TaggedValue::FromHeapObject(method_fn), dummy_id);
            } else {
                ctor_fn->AddInstanceField("#" + mangled, TaggedValue::FromHeapObject(method_fn), true /* is_method */);
            }
        } else if (m_name.rfind("__get__", 0) == 0) {
            std::string prop = m_name.substr(7);
            TaggedValue existing_setter = TaggedValue::Undefined();
            if (const auto* acc = target_obj->GetAccessor(prop)) {
                existing_setter = acc->setter;
            }
            target_obj->SetAccessor(prop, TaggedValue::FromHeapObject(method_fn), existing_setter, PropertyAttributes::Configurable);
        } else if (m_name.rfind("__set__", 0) == 0) {
            std::string prop = m_name.substr(7);
            TaggedValue existing_getter = TaggedValue::Undefined();
            if (const auto* acc = target_obj->GetAccessor(prop)) {
                existing_getter = acc->getter;
            }
            target_obj->SetAccessor(prop, existing_getter, TaggedValue::FromHeapObject(method_fn), PropertyAttributes::Configurable);
        } else {
            target_obj->SetNamedProperty(m_name, TaggedValue::FromHeapObject(method_fn), dummy_id);
            target_obj->SetOwnPropertyAttributes(m_name, PropertyAttributes::Writable | PropertyAttributes::Configurable);
        }
    }

    return ctor_fn;
}

template <typename TClassNode>
void BytecodeEmitter::EmitClassRuntimeSetup(TClassNode* node, uint8_t ctor_reg, const ClassRuntimeInfo& info) {
    // 1. Evaluate arbitrary heritage expression if present and link prototypes
    bool need_runtime_super = (node->SuperExpr() != nullptr);
    if (need_runtime_super && !node->SuperName().empty() && node->SuperName() != "__expr__" && node->SuperName() != "null") {
        if (LookupFunction(node->SuperName()) != nullptr) {
            need_runtime_super = false;
        }
    }
    if (need_runtime_super) {
        node->SuperExpr()->Accept(this);
        uint8_t super_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(super_reg);

        // Object.setPrototypeOf(ctor, super_val) & Object.setPrototypeOf(ctor.prototype, super_val.prototype)
        uint16_t obj_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("Object")));
        uint16_t setp_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("setPrototypeOf")));
        uint16_t proto_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("prototype")));

        bytecode_->EmitOpcode(Opcode::LdaGlobal);
        bytecode_->EmitU16(obj_idx);
        uint8_t obj_glob = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(obj_glob);

        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(obj_glob);
        bytecode_->EmitU16(setp_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        uint8_t setp_fn = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(setp_fn);

        uint8_t args_c = AllocateRegisterRange(2);
        bytecode_->EmitOpcode(Opcode::Mov);
        bytecode_->EmitU8(ctor_reg);
        bytecode_->EmitU8(args_c);
        bytecode_->EmitOpcode(Opcode::Mov);
        bytecode_->EmitU8(super_reg);
        bytecode_->EmitU8(static_cast<uint8_t>(args_c + 1));
        bytecode_->EmitOpcode(Opcode::CallMethod);
        bytecode_->EmitU8(setp_fn);
        bytecode_->EmitU8(obj_glob);
        bytecode_->EmitU8(args_c);
        bytecode_->EmitU8(2);
        bytecode_->EmitU16(next_feedback_slot_++);

        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(ctor_reg);
        bytecode_->EmitU16(proto_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(args_c);

        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(super_reg);
        bytecode_->EmitU16(proto_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(static_cast<uint8_t>(args_c + 1));

        bytecode_->EmitOpcode(Opcode::CallMethod);
        bytecode_->EmitU8(setp_fn);
        bytecode_->EmitU8(obj_glob);
        bytecode_->EmitU8(args_c);
        bytecode_->EmitU8(2);
        bytecode_->EmitU16(next_feedback_slot_++);

        FreeRegisterRange(args_c, 2);
        FreeRegister(setp_fn);
        FreeRegister(obj_glob);
        FreeRegister(super_reg);
    }

    // 2. Evaluate computed instance field keys into hidden ck_bag
    if (info.ck_bag && !info.computed_inst_keys.empty()) {
        uint8_t bag_reg = AllocateRegister();
        uint16_t bag_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(info.ck_bag));
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(bag_idx);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(bag_reg);

        for (const auto& [slot_name, key_expr] : info.computed_inst_keys) {
            key_expr->Accept(this);
            bytecode_->EmitOpcode(Opcode::ToPropertyKey);
            uint16_t slot_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(slot_name)));
            bytecode_->EmitOpcode(Opcode::StaNamed);
            bytecode_->EmitU8(bag_reg);
            bytecode_->EmitU16(slot_idx);
            bytecode_->EmitU16(next_feedback_slot_++);
        }
        FreeRegister(bag_reg);
    }

    // 3. Evaluate & attach computed methods / getters / setters
    if (!info.computed_methods.empty()) {
        uint8_t proto_reg = AllocateRegister();
        uint16_t proto_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("prototype")));
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(ctor_reg);
        bytecode_->EmitU16(proto_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(proto_reg);

        for (const auto& [m_node, m_fn] : info.computed_methods) {
            m_node->ComputedKey()->Accept(this);
            bytecode_->EmitOpcode(Opcode::ToPropertyKey);
            uint8_t key_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(key_reg);

            uint8_t target_reg = m_node->IsStatic() ? ctor_reg : proto_reg;
            uint16_t fn_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(m_fn));
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(fn_idx);

            if (m_node->IsGetter()) {
                bytecode_->EmitOpcode(Opcode::DefineGetterKeyed);
                bytecode_->EmitU8(target_reg);
                bytecode_->EmitU8(key_reg);
            } else if (m_node->IsSetter()) {
                bytecode_->EmitOpcode(Opcode::DefineSetterKeyed);
                bytecode_->EmitU8(target_reg);
                bytecode_->EmitU8(key_reg);
            } else {
                bytecode_->EmitOpcode(Opcode::StaKeyed);
                bytecode_->EmitU8(target_reg);
                bytecode_->EmitU8(key_reg);
                bytecode_->EmitU16(next_feedback_slot_++);
            }
            FreeRegister(key_reg);
        }
        FreeRegister(proto_reg);
    }

    // 4. Evaluate & attach computed / non-literal static fields
    for (size_t fi : info.runtime_static_field_indices) {
        const auto& f = node->Fields()[fi];
        std::string fname = f.name;
        if (fname.rfind("__static__", 0) == 0) fname = fname.substr(10);

        if (f.computed_key) {
            f.computed_key->Accept(this);
            bytecode_->EmitOpcode(Opcode::ToPropertyKey);
            uint8_t key_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(key_reg);

            if (f.initializer) f.initializer->Accept(this);
            else bytecode_->EmitOpcode(Opcode::LdaUndefined);

            bytecode_->EmitOpcode(Opcode::StaKeyed);
            bytecode_->EmitU8(ctor_reg);
            bytecode_->EmitU8(key_reg);
            bytecode_->EmitU16(next_feedback_slot_++);
            FreeRegister(key_reg);
        } else {
            if (f.initializer) f.initializer->Accept(this);
            else bytecode_->EmitOpcode(Opcode::LdaUndefined);

            if (!fname.empty() && fname[0] == '#') {
                std::string mangled = LookupPrivateName(fname.substr(1));
                uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(mangled)));
                bytecode_->EmitOpcode(Opcode::StaPrivate);
                bytecode_->EmitU8(ctor_reg);
                bytecode_->EmitU16(name_idx);
            } else {
                uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(fname)));
                bytecode_->EmitOpcode(Opcode::StaNamed);
                bytecode_->EmitU8(ctor_reg);
                bytecode_->EmitU16(name_idx);
                bytecode_->EmitU16(next_feedback_slot_++);
            }
        }
    }

    // 5. Execute static initialization blocks with `this = ctor_fn`
    for (JSFunction* sb_fn : info.static_blocks) {
        uint8_t sb_reg = AllocateRegister();
        uint16_t sb_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sb_fn));
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(sb_idx);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(sb_reg);
        bytecode_->EmitOpcode(Opcode::CallMethod);
        bytecode_->EmitU8(sb_reg);
        bytecode_->EmitU8(ctor_reg);
        bytecode_->EmitU8(0);
        bytecode_->EmitU8(0);
        bytecode_->EmitU16(next_feedback_slot_++);
        FreeRegister(sb_reg);
    }
}

template JSFunction* BytecodeEmitter::EmitClassDefinition<ClassDeclStmt>(ClassDeclStmt* node, ClassRuntimeInfo* out_info);
template JSFunction* BytecodeEmitter::EmitClassDefinition<ClassExpr>(ClassExpr* node, ClassRuntimeInfo* out_info);
template void BytecodeEmitter::EmitClassRuntimeSetup<ClassDeclStmt>(ClassDeclStmt* node, uint8_t ctor_reg, const ClassRuntimeInfo& info);
template void BytecodeEmitter::EmitClassRuntimeSetup<ClassExpr>(ClassExpr* node, uint8_t ctor_reg, const ClassRuntimeInfo& info);

void BytecodeEmitter::VisitClassDecl(ClassDeclStmt* node) {
    ClassRuntimeInfo info;
    JSFunction* ctor_fn = EmitClassDefinition(node, &info);
    uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(ctor_fn));
    uint8_t fn_reg = AllocateRegister();
    scope_[node->Name()] = fn_reg;

    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(const_idx);
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(fn_reg);
    EmitClassRuntimeSetup(node, fn_reg, info);
}

void BytecodeEmitter::VisitClassExpr(ClassExpr* node) {
    ClassRuntimeInfo info;
    JSFunction* ctor_fn = EmitClassDefinition(node, &info);
    uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(ctor_fn));
    uint8_t fn_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(const_idx);
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(fn_reg);
    EmitClassRuntimeSetup(node, fn_reg, info);
    bytecode_->EmitOpcode(Opcode::Ldar);
    bytecode_->EmitU8(fn_reg);
    FreeRegister(fn_reg);
}

void BytecodeEmitter::VisitPrivateIdentifier(PrivateIdentifierExpr* node) {
    (void)node;
    throw std::runtime_error("SyntaxError: Unexpected private identifier");
}

void BytecodeEmitter::VisitThrow(ThrowStmt* node) {
    node->GetExpr()->Accept(this);
    bytecode_->EmitOpcode(Opcode::Throw);
}

void BytecodeEmitter::VisitTryCatch(TryCatchStmt* node) {
    Label catch_label;
    Label end_label;

    try_stack_.push_back({true, node->FinallyBlock()});

    bytecode_->EmitOpcode(Opcode::PushExceptionHandler);
    size_t handler_patch_offset = bytecode_->CurrentOffset();
    catch_label.forward_jumps.push_back(handler_patch_offset);
    bytecode_->EmitI32(0);

    node->TryBlock()->Accept(this);
    bytecode_->EmitOpcode(Opcode::PopExceptionHandler);
    try_stack_.pop_back();

    if (node->FinallyBlock()) {
        node->FinallyBlock()->Accept(this);
    }
    EmitJump(Opcode::Jump, end_label);

    Bind(catch_label);
    if (node->CatchBlock()) {
        if (!node->CatchParam().empty()) {
            uint8_t err_reg = AllocateRegister();
            scope_[node->CatchParam()] = err_reg;
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(err_reg);
        }

        if (node->FinallyBlock()) {
            Label catch_err_label;

            try_stack_.push_back({true, node->FinallyBlock()});
            bytecode_->EmitOpcode(Opcode::PushExceptionHandler);
            size_t catch_patch_offset = bytecode_->CurrentOffset();
            catch_err_label.forward_jumps.push_back(catch_patch_offset);
            bytecode_->EmitI32(0);

            node->CatchBlock()->Accept(this);

            bytecode_->EmitOpcode(Opcode::PopExceptionHandler);
            try_stack_.pop_back();

            node->FinallyBlock()->Accept(this);
            EmitJump(Opcode::Jump, end_label);

            Bind(catch_err_label);
            uint8_t rethrow_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(rethrow_reg);
            node->FinallyBlock()->Accept(this);
            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(rethrow_reg);
            bytecode_->EmitOpcode(Opcode::Throw);
            FreeRegister(rethrow_reg);
        } else {
            node->CatchBlock()->Accept(this);
        }
    } else if (node->FinallyBlock()) {
        uint8_t rethrow_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rethrow_reg);
        node->FinallyBlock()->Accept(this);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(rethrow_reg);
        bytecode_->EmitOpcode(Opcode::Throw);
        FreeRegister(rethrow_reg);
    }

    Bind(end_label);
}

void BytecodeEmitter::VisitReturn(ReturnStmt* node) {
    if (node->Value()) {
        node->Value()->Accept(this);
    } else {
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
    }
    if (!try_stack_.empty()) {
        uint8_t ret_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(ret_reg);

        auto saved_stack = try_stack_;
        bool finally_returned = false;

        while (!try_stack_.empty()) {
            TryContext top = try_stack_.back();
            try_stack_.pop_back();

            if (top.has_handler) {
                bytecode_->EmitOpcode(Opcode::PopExceptionHandler);
            }
            if (top.finally_block) {
                top.finally_block->Accept(this);
                if (!bytecode_->Code().empty() && bytecode_->Code().back() == static_cast<uint8_t>(Opcode::Return)) {
                    finally_returned = true;
                    break;
                }
            }
        }
        try_stack_ = std::move(saved_stack);

        if (finally_returned) {
            FreeRegister(ret_reg);
            return;
        }

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(ret_reg);
        FreeRegister(ret_reg);
    }
    bytecode_->EmitOpcode(Opcode::Return);
}

void BytecodeEmitter::VisitProgram(Program* node) {
    for (const auto& stmt : node->Statements()) {
        if (dynamic_cast<FunctionDeclStmt*>(stmt.get())) {
            stmt->Accept(this);
        }
    }
    for (const auto& stmt : node->Statements()) {
        if (!dynamic_cast<FunctionDeclStmt*>(stmt.get())) {
            stmt->Accept(this);
        }
    }
}

void BytecodeEmitter::VisitTemplateLiteral(TemplateLiteralExpr* node) {
    assert(node->Quasis().size() == node->Expressions().size() + 1);

    auto* s0 = AllocateRuntime<JSString>(node->Quasis()[0]);
    uint16_t c0 = bytecode_->AddConstant(TaggedValue::FromHeapObject(s0));
    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(c0);

    for (size_t i = 0; i < node->Expressions().size(); ++i) {
        uint8_t lhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(lhs_reg);

        node->Expressions()[i]->Accept(this);
        uint8_t rhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rhs_reg);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(lhs_reg);
        uint16_t add_slot1 = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::Add);
        bytecode_->EmitU8(rhs_reg);
        bytecode_->EmitU16(add_slot1);

        FreeRegister(rhs_reg);
        FreeRegister(lhs_reg);

        if (!node->Quasis()[i + 1].empty()) {
            uint8_t str_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(str_reg);

            auto* q_str = AllocateRuntime<JSString>(node->Quasis()[i + 1]);
            uint16_t q_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(q_str));
            uint8_t q_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(q_idx);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(q_reg);

            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(str_reg);
            uint16_t add_slot2 = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::Add);
            bytecode_->EmitU8(q_reg);
            bytecode_->EmitU16(add_slot2);

            FreeRegister(q_reg);
            FreeRegister(str_reg);
        }
    }
}

void BytecodeEmitter::VisitOptionalPropertyAccess(OptionalPropertyAccessExpr* node) {
    node->Object()->Accept(this);
    Label is_nullish;
    Label done;
    EmitJump(Opcode::JumpIfNullish, is_nullish);

    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    auto* s = InternString(node->Property());
    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
    uint16_t slot = next_feedback_slot_++;

    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(slot);
    FreeRegister(obj_reg);

    EmitJump(Opcode::Jump, done);

    Bind(is_nullish);
    bytecode_->EmitOpcode(Opcode::LdaUndefined);

    Bind(done);
}

void BytecodeEmitter::VisitOptionalIndexAccess(OptionalIndexAccessExpr* node) {
    node->Object()->Accept(this);
    Label is_nullish;
    Label done;
    EmitJump(Opcode::JumpIfNullish, is_nullish);

    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    node->Index()->Accept(this);
    uint8_t idx_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(idx_reg);

    uint16_t slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(idx_reg);
    bytecode_->EmitU16(slot);

    FreeRegister(idx_reg);
    FreeRegister(obj_reg);
    EmitJump(Opcode::Jump, done);

    Bind(is_nullish);
    bytecode_->EmitOpcode(Opcode::LdaUndefined);

    Bind(done);
}

void BytecodeEmitter::VisitOptionalCall(OptionalCallExpr* node) {
    Expr* unwrap_callee = node->Callee();

    if (auto* prop = dynamic_cast<PropertyAccessExpr*>(unwrap_callee)) {
        if (auto* id = dynamic_cast<IdentifierExpr*>(prop->Object()); id && id->Name() == "super") {
            uint8_t this_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaThis);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);

            JSObject* sp = LookupSuperProto();
            if (sp) {
                uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
                bytecode_->EmitOpcode(Opcode::LdaConstant);
                bytecode_->EmitU16(const_idx);
            } else {
                prop->Object()->Accept(this);
            }
            uint8_t super_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(super_reg);

            auto* s = InternString(prop->Property());
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
            uint16_t slot = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::LdaNamed);
            bytecode_->EmitU8(super_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);
            FreeRegister(super_reg);

            Label is_nullish;
            Label done;
            if (node->IsOptional()) {
                EmitJump(Opcode::JumpIfNullish, is_nullish);
            }

            uint8_t callee_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(callee_reg);

            bool has_spread = false;
            uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
            EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

            uint16_t call_slot = next_feedback_slot_++;
            if (has_spread) {
                bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
                bytecode_->EmitU8(callee_reg);
                bytecode_->EmitU8(this_reg);
                bytecode_->EmitU8(arr_reg);
                bytecode_->EmitU16(call_slot);
            } else {
                bytecode_->EmitOpcode(Opcode::CallMethod);
                bytecode_->EmitU8(callee_reg);
                bytecode_->EmitU8(this_reg);
                bytecode_->EmitU8(args_start);
                bytecode_->EmitU8(arg_count);
                bytecode_->EmitU16(call_slot);
            }

            CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
            FreeRegister(callee_reg);
            FreeRegister(this_reg);

            if (node->IsOptional()) {
                EmitJump(Opcode::Jump, done);
                Bind(is_nullish);
                bytecode_->EmitOpcode(Opcode::LdaUndefined);
                Bind(done);
            }
            return;
        }

        prop->Object()->Accept(this);
        uint8_t this_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(this_reg);

        auto* s = InternString(prop->Property());
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(this_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);

        Label is_nullish;
        Label done;
        if (node->IsOptional()) {
            EmitJump(Opcode::JumpIfNullish, is_nullish);
        }

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);

        if (node->IsOptional()) {
            EmitJump(Opcode::Jump, done);
            Bind(is_nullish);
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            Bind(done);
        }
        return;
    }

    if (auto* opt_prop = dynamic_cast<OptionalPropertyAccessExpr*>(unwrap_callee)) {
        opt_prop->Object()->Accept(this);
        Label is_nullish;
        Label done;
        EmitJump(Opcode::JumpIfNullish, is_nullish);

        uint8_t this_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(this_reg);

        auto* s = InternString(opt_prop->Property());
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(s));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(this_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);

        if (node->IsOptional()) {
            EmitJump(Opcode::JumpIfNullish, is_nullish);
        }

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);

        EmitJump(Opcode::Jump, done);

        Bind(is_nullish);
        bytecode_->EmitOpcode(Opcode::LdaUndefined);

        Bind(done);
        return;
    }

    if (auto* idx = dynamic_cast<IndexAccessExpr*>(unwrap_callee)) {
        uint8_t this_reg = AllocateRegister();
        uint8_t obj_reg = 0;
        bool is_super = false;
        if (auto* id = dynamic_cast<IdentifierExpr*>(idx->Object()); id && id->Name() == "super") {
            is_super = true;
            bytecode_->EmitOpcode(Opcode::LdaThis);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);

            JSObject* sp = LookupSuperProto();
            if (sp) {
                uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(sp));
                bytecode_->EmitOpcode(Opcode::LdaConstant);
                bytecode_->EmitU16(const_idx);
            } else {
                idx->Object()->Accept(this);
            }
            obj_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(obj_reg);
        } else {
            idx->Object()->Accept(this);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(this_reg);
            obj_reg = this_reg;
        }

        idx->Index()->Accept(this);
        uint8_t key_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(key_reg);

        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaKeyed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(slot);
        FreeRegister(key_reg);
        if (is_super) {
            FreeRegister(obj_reg);
        }

        Label is_nullish;
        Label done;
        if (node->IsOptional()) {
            EmitJump(Opcode::JumpIfNullish, is_nullish);
        }

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);

        if (node->IsOptional()) {
            EmitJump(Opcode::Jump, done);
            Bind(is_nullish);
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
            Bind(done);
        }
        return;
    }

    if (auto* opt_idx = dynamic_cast<OptionalIndexAccessExpr*>(unwrap_callee)) {
        opt_idx->Object()->Accept(this);
        Label is_nullish;
        Label done;
        EmitJump(Opcode::JumpIfNullish, is_nullish);

        uint8_t this_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(this_reg);

        opt_idx->Index()->Accept(this);
        uint8_t key_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(key_reg);

        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaKeyed);
        bytecode_->EmitU8(this_reg);
        bytecode_->EmitU8(key_reg);
        bytecode_->EmitU16(slot);
        FreeRegister(key_reg);

        if (node->IsOptional()) {
            EmitJump(Opcode::JumpIfNullish, is_nullish);
        }

        uint8_t callee_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(callee_reg);

        bool has_spread = false;
        uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
        EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

        uint16_t call_slot = next_feedback_slot_++;
        if (has_spread) {
            bytecode_->EmitOpcode(Opcode::CallMethodWithSpread);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(arr_reg);
            bytecode_->EmitU16(call_slot);
        } else {
            bytecode_->EmitOpcode(Opcode::CallMethod);
            bytecode_->EmitU8(callee_reg);
            bytecode_->EmitU8(this_reg);
            bytecode_->EmitU8(args_start);
            bytecode_->EmitU8(arg_count);
            bytecode_->EmitU16(call_slot);
        }

        CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
        FreeRegister(callee_reg);
        FreeRegister(this_reg);

        EmitJump(Opcode::Jump, done);

        Bind(is_nullish);
        bytecode_->EmitOpcode(Opcode::LdaUndefined);

        Bind(done);
        return;
    }

    // Default: plain optional call fn?.() or (fn)?.()
    node->Callee()->Accept(this);
    Label is_nullish;
    Label done;
    if (node->IsOptional()) {
        EmitJump(Opcode::JumpIfNullish, is_nullish);
    }

    uint8_t callee_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(callee_reg);

    bool has_spread = false;
    uint8_t arr_reg = 0, args_start = 0, arg_count = 0;
    EmitCallArguments(node->Args(), has_spread, arr_reg, args_start, arg_count);

    uint16_t slot = next_feedback_slot_++;
    if (has_spread) {
        bytecode_->EmitOpcode(Opcode::CallWithSpread);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(arr_reg);
        bytecode_->EmitU16(slot);
    } else {
        bytecode_->EmitOpcode(Opcode::Call);
        bytecode_->EmitU8(callee_reg);
        bytecode_->EmitU8(args_start);
        bytecode_->EmitU8(arg_count);
        bytecode_->EmitU16(slot);
    }

    CleanupCallArguments(has_spread, arr_reg, args_start, arg_count);
    FreeRegister(callee_reg);

    if (node->IsOptional()) {
        EmitJump(Opcode::Jump, done);
        Bind(is_nullish);
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
        Bind(done);
    }
}

void BytecodeEmitter::VisitSpread(SpreadExpr* node) {
    node->GetExpr()->Accept(this);
}

void BytecodeEmitter::VisitYield(YieldExpr* node) {
    if (!node->IsDelegate()) {
        if (node->GetExpr()) {
            node->GetExpr()->Accept(this);
        } else {
            bytecode_->EmitOpcode(Opcode::LdaUndefined);
        }
        bytecode_->EmitOpcode(Opcode::Yield);
        return;
    }

    if (node->GetExpr()) {
        node->GetExpr()->Accept(this);
    } else {
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
    }
    uint8_t src_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(src_reg);

    uint8_t iter_fn_reg = AllocateRegister();
    if (is_async_) {
        uint16_t async_iter_sym_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("@@asyncIterator")));
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(src_reg);
        bytecode_->EmitU16(async_iter_sym_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        Label have_iter_fn;
        EmitJump(Opcode::JumpIfNotNullish, have_iter_fn);
        uint16_t iter_sym_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("@@iterator")));
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(src_reg);
        bytecode_->EmitU16(iter_sym_idx);
        bytecode_->EmitU16(next_feedback_slot_++);
        Bind(have_iter_fn);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(iter_fn_reg);
    } else {
        uint16_t iter_sym_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("@@iterator")));
        uint16_t slot1 = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(src_reg);
        bytecode_->EmitU16(iter_sym_idx);
        bytecode_->EmitU16(slot1);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(iter_fn_reg);
    }

    uint16_t slot2 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::CallMethod);
    bytecode_->EmitU8(iter_fn_reg);
    bytecode_->EmitU8(src_reg);
    bytecode_->EmitU8(0);
    bytecode_->EmitU8(0);
    bytecode_->EmitU16(slot2);

    uint8_t iter_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(iter_reg);

    uint16_t next_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("next")));
    uint16_t done_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("done")));
    uint16_t value_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("value")));

    Label loop_head;
    Label loop_exit;
    Bind(loop_head);

    uint16_t slot3 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(iter_reg);
    bytecode_->EmitU16(next_idx);
    bytecode_->EmitU16(slot3);

    uint8_t next_fn_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(next_fn_reg);

    uint16_t slot4 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::CallMethod);
    bytecode_->EmitU8(next_fn_reg);
    bytecode_->EmitU8(iter_reg);
    bytecode_->EmitU8(0);
    bytecode_->EmitU8(0);
    bytecode_->EmitU16(slot4);

    if (is_async_) {
        bytecode_->EmitOpcode(Opcode::Await);
    }

    uint8_t step_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(step_reg);

    uint16_t slot5 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(step_reg);
    bytecode_->EmitU16(done_idx);
    bytecode_->EmitU16(slot5);

    EmitJump(Opcode::JumpIfTrue, loop_exit);

    uint16_t slot6 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(step_reg);
    bytecode_->EmitU16(value_idx);
    bytecode_->EmitU16(slot6);

    if (is_async_) {
        bytecode_->EmitOpcode(Opcode::Await);
    }

    bytecode_->EmitOpcode(Opcode::Yield);
    EmitJump(Opcode::Jump, loop_head);

    Bind(loop_exit);
    uint16_t slot7 = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(step_reg);
    bytecode_->EmitU16(value_idx);
    bytecode_->EmitU16(slot7);

    if (is_async_) {
        bytecode_->EmitOpcode(Opcode::Await);
    }

    FreeRegister(step_reg);
    FreeRegister(next_fn_reg);
    FreeRegister(iter_reg);
    FreeRegister(iter_fn_reg);
    FreeRegister(src_reg);
}

void BytecodeEmitter::VisitAwait(AwaitExpr* node) {
    if (node->GetExpr()) {
        node->GetExpr()->Accept(this);
    } else {
        bytecode_->EmitOpcode(Opcode::LdaUndefined);
    }
    bytecode_->EmitOpcode(Opcode::Await);
}

void BytecodeEmitter::VisitImportMeta(ImportMetaExpr*) {
    void* mod_ptr = current_module_;
    BytecodeEmitter* cur = this;
    while (!mod_ptr && cur->parent_emitter_) {
        cur = cur->parent_emitter_;
        mod_ptr = cur->current_module_;
    }
    JSObject* meta_obj = nullptr;
    if (mod_ptr) {
        auto* mod = reinterpret_cast<SourceTextModuleRecord*>(mod_ptr);
        meta_obj = mod->GetImportMeta(Realm::Current());
    }
    if (!meta_obj && Realm::Current()) {
        meta_obj = AllocateRuntime<JSObject>(Realm::Current()->GetRootShape());
    }
    uint16_t const_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(meta_obj));
    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(const_idx);
}

void BytecodeEmitter::VisitDynamicImport(DynamicImportExpr* node) {
    node->Specifier()->Accept(this);
    uint8_t spec_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(spec_reg);

    uint8_t global_reg = AllocateRegister();
    uint16_t fn_name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("__aether_dynamic_import")));
    uint16_t slot1 = next_feedback_slot_++;
    uint16_t slot2 = next_feedback_slot_++;

    uint16_t glob_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(Realm::Current()->GetGlobalObject()));
    bytecode_->EmitOpcode(Opcode::LdaConstant);
    bytecode_->EmitU16(glob_const);
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(global_reg);

    uint8_t callee_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(global_reg);
    bytecode_->EmitU16(fn_name_idx);
    bytecode_->EmitU16(slot1);
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(callee_reg);

    bytecode_->EmitOpcode(Opcode::Call);
    bytecode_->EmitU8(callee_reg);
    bytecode_->EmitU8(spec_reg);
    bytecode_->EmitU8(1);
    bytecode_->EmitU16(slot2);

    FreeRegister(callee_reg);
    FreeRegister(global_reg);
    FreeRegister(spec_reg);
}

void BytecodeEmitter::VisitImportDecl(ImportDeclStmt*) {
    // Declarative bindings resolved during ModuleLink
}

void BytecodeEmitter::VisitExportDecl(ExportDeclStmt* node) {
    if (node->IsDefault()) {
        if (node->Declaration()) {
            node->Declaration()->Accept(this);
            void* mod_ptr = current_module_;
            if (mod_ptr) {
                auto* mod = reinterpret_cast<SourceTextModuleRecord*>(mod_ptr);
                if (auto* fn_decl = dynamic_cast<FunctionDeclStmt*>(node->Declaration())) {
                    JSFunction* fn = LookupFunction(fn_decl->Name());
                    if (fn) {
                        uint32_t dummy_id = 9999;
                        mod->GetEnvironment()->SetNamedProperty("default", TaggedValue::FromHeapObject(fn), dummy_id);
                    }
                }
            }
        } else if (node->DefaultExpr()) {
            node->DefaultExpr()->Accept(this);
            void* mod_ptr = current_module_;
            if (mod_ptr) {
                auto* mod = reinterpret_cast<SourceTextModuleRecord*>(mod_ptr);
                uint8_t val_reg = AllocateRegister();
                bytecode_->EmitOpcode(Opcode::Star);
                bytecode_->EmitU8(val_reg);

                uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(mod->GetEnvironment()));
                uint8_t env_reg = AllocateRegister();
                bytecode_->EmitOpcode(Opcode::LdaConstant);
                bytecode_->EmitU16(obj_const);
                bytecode_->EmitOpcode(Opcode::Star);
                bytecode_->EmitU8(env_reg);

                uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString("default")));
                uint16_t slot = next_feedback_slot_++;

                bytecode_->EmitOpcode(Opcode::Ldar);
                bytecode_->EmitU8(val_reg);
                bytecode_->EmitOpcode(Opcode::StaNamed);
                bytecode_->EmitU8(env_reg);
                bytecode_->EmitU16(name_idx);
                bytecode_->EmitU16(slot);

                FreeRegister(env_reg);
                FreeRegister(val_reg);
            }
        }
        return;
    }

    if (node->Declaration()) {
        node->Declaration()->Accept(this);
    }
}

void BytecodeEmitter::VisitWith(WithStmt* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    bytecode_->EmitOpcode(Opcode::PushWith);
    bytecode_->EmitU8(obj_reg);
    with_object_stack_.push_back(obj_reg);

    node->Body()->Accept(this);

    with_object_stack_.pop_back();
    bytecode_->EmitOpcode(Opcode::PopWith);
    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitPrivateAccess(PrivateAccessExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(LookupPrivateName(node->Name()))));
    bytecode_->EmitOpcode(Opcode::LdaPrivate);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);

    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitCompoundAssign(CompoundAssignExpr* node) {
    if (IsConstBinding(node->Target())) {
        EmitTypeError("Assignment to constant variable.");
        return;
    }
    if (IsNFEBinding(node->Target())) {
        if (is_strict_) {
            EmitTypeError("Assignment to constant variable.");
            return;
        }
        node->Rhs()->Accept(this);
        return;
    }
    auto res = ResolveVariable(node->Target());
    if (res.kind == VarResolution::ImportedBinding) {
        throw std::runtime_error("TypeError: Assignment to constant variable or imported binding '" + node->Target() + "'");
        return;
    }

    // 1. Load current value
    if (res.kind == VarResolution::LocalReg) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res.reg);
    } else if (res.kind == VarResolution::ContextSlot) {
        bytecode_->EmitOpcode(Opcode::LdaContextSlot);
        bytecode_->EmitU8(res.depth);
        bytecode_->EmitU16(res.slot);
    } else if (res.kind == VarResolution::ModuleLocal) {
        uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
        uint8_t obj_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::LdaConstant);
        bytecode_->EmitU16(obj_const);
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(obj_reg);

        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
        uint16_t slot = next_feedback_slot_++;
        bytecode_->EmitOpcode(Opcode::LdaNamed);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitU16(slot);
        FreeRegister(obj_reg);
    } else {
        uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Target())));
        bytecode_->EmitOpcode(Opcode::LdaGlobal);
        bytecode_->EmitU16(name_idx);
    }

    auto emit_store = [&]() {
        if (res.kind == VarResolution::LocalReg) {
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(res.reg);
        } else if (res.kind == VarResolution::ContextSlot) {
            bytecode_->EmitOpcode(Opcode::StaContextSlot);
            bytecode_->EmitU8(res.depth);
            bytecode_->EmitU16(res.slot);
        } else if (res.kind == VarResolution::ModuleLocal) {
            uint8_t val_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(val_reg);

            uint16_t obj_const = bytecode_->AddConstant(TaggedValue::FromHeapObject(res.module_target_obj));
            uint8_t env_reg = AllocateRegister();
            bytecode_->EmitOpcode(Opcode::LdaConstant);
            bytecode_->EmitU16(obj_const);
            bytecode_->EmitOpcode(Opcode::Star);
            bytecode_->EmitU8(env_reg);

            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(res.property_name)));
            uint16_t slot = next_feedback_slot_++;
            bytecode_->EmitOpcode(Opcode::Ldar);
            bytecode_->EmitU8(val_reg);
            bytecode_->EmitOpcode(Opcode::StaNamed);
            bytecode_->EmitU8(env_reg);
            bytecode_->EmitU16(name_idx);
            bytecode_->EmitU16(slot);
            FreeRegister(env_reg);
            FreeRegister(val_reg);
        } else {
            uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Target())));
            bytecode_->EmitOpcode(Opcode::StaGlobal);
            bytecode_->EmitU16(name_idx);
        }
        SyncAccumulatorToArguments(node->Target());
    };

    if (node->Op() == BinaryOp::LogicalAnd) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfFalse, short_circuit);
        node->Rhs()->Accept(this);
        emit_store();
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::LogicalOr) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfTrue, short_circuit);
        node->Rhs()->Accept(this);
        emit_store();
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::NullishCoalescing) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfNotNullish, short_circuit);
        node->Rhs()->Accept(this);
        emit_store();
        Bind(short_circuit);
    } else {
        uint8_t cur_val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(cur_val_reg);

        node->Rhs()->Accept(this);
        uint8_t rhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rhs_reg);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(cur_val_reg);

        EmitBinaryOp(node->Op(), rhs_reg);

        emit_store();

        FreeRegister(rhs_reg);
        FreeRegister(cur_val_reg);
    }
}

void BytecodeEmitter::VisitCompoundPrivateAssign(CompoundPrivateAssignExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(LookupPrivateName(node->Name()))));
    bytecode_->EmitOpcode(Opcode::LdaPrivate);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);

    if (node->Op() == BinaryOp::LogicalAnd) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfFalse, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        bytecode_->EmitOpcode(Opcode::StaPrivate);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::LogicalOr) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfTrue, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        bytecode_->EmitOpcode(Opcode::StaPrivate);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else if (node->Op() == BinaryOp::NullishCoalescing) {
        Label short_circuit;
        EmitJump(Opcode::JumpIfNotNullish, short_circuit);
        node->Rhs()->Accept(this);
        uint8_t val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(val_reg);
        bytecode_->EmitOpcode(Opcode::StaPrivate);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(val_reg);
        FreeRegister(val_reg);
        Bind(short_circuit);
    } else {
        uint8_t cur_val_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(cur_val_reg);

        node->Rhs()->Accept(this);
        uint8_t rhs_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(rhs_reg);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(cur_val_reg);

        EmitBinaryOp(node->Op(), rhs_reg);

        uint8_t res_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(res_reg);

        bytecode_->EmitOpcode(Opcode::StaPrivate);
        bytecode_->EmitU8(obj_reg);
        bytecode_->EmitU16(name_idx);

        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(res_reg);

        FreeRegister(res_reg);
        FreeRegister(rhs_reg);
        FreeRegister(cur_val_reg);
    }

    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitUpdateProperty(UpdatePropertyExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    uint16_t name_idx = bytecode_->AddConstant(TaggedValue::FromHeapObject(InternString(node->Property())));
    uint16_t lda_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(lda_slot);

    bytecode_->EmitOpcode(Opcode::ToNumeric);

    uint8_t old_reg = 0;
    if (!node->IsPrefix()) {
        old_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(old_reg);
    }

    if (node->Op() == UpdateOp::Increment) {
        bytecode_->EmitOpcode(Opcode::Inc);
    } else {
        bytecode_->EmitOpcode(Opcode::Dec);
    }

    uint16_t sta_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::StaNamed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU16(name_idx);
    bytecode_->EmitU16(sta_slot);

    if (!node->IsPrefix()) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(old_reg);
        FreeRegister(old_reg);
    }

    FreeRegister(obj_reg);
}

void BytecodeEmitter::VisitUpdateIndex(UpdateIndexExpr* node) {
    node->Object()->Accept(this);
    uint8_t obj_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(obj_reg);

    node->Index()->Accept(this);
    uint8_t key_reg = AllocateRegister();
    bytecode_->EmitOpcode(Opcode::Star);
    bytecode_->EmitU8(key_reg);

    uint16_t lda_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::LdaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(key_reg);
    bytecode_->EmitU16(lda_slot);

    bytecode_->EmitOpcode(Opcode::ToNumeric);

    uint8_t old_reg = 0;
    if (!node->IsPrefix()) {
        old_reg = AllocateRegister();
        bytecode_->EmitOpcode(Opcode::Star);
        bytecode_->EmitU8(old_reg);
    }

    if (node->Op() == UpdateOp::Increment) {
        bytecode_->EmitOpcode(Opcode::Inc);
    } else {
        bytecode_->EmitOpcode(Opcode::Dec);
    }

    uint16_t sta_slot = next_feedback_slot_++;
    bytecode_->EmitOpcode(Opcode::StaKeyed);
    bytecode_->EmitU8(obj_reg);
    bytecode_->EmitU8(key_reg);
    bytecode_->EmitU16(sta_slot);

    if (!node->IsPrefix()) {
        bytecode_->EmitOpcode(Opcode::Ldar);
        bytecode_->EmitU8(old_reg);
        FreeRegister(old_reg);
    }

    FreeRegister(key_reg);
    FreeRegister(obj_reg);
}

} // namespace aether
