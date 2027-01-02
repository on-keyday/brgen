
import * as caller from "./caller.js";
import type { EBMGenOption, ExtraSourceFile, TraceID } from "./msg.js";
import { isJobResult } from "./msg.js";
import type { UpdateTracer } from "./update.js";
import * as inc from "./cpp_include.js";
import type { BMGenOption, COption, CallOption, CppOption, GoOption, JobResult, RustOption, TSOption } from "./msg.js";
import  { Cpp2Option,Language, Rust2Option } from "./msg.js";
import {ast2ts} from "ast2ts";
import {ConfigKey} from "../common/types.js";
import { BM_LANGUAGES, BM_LSP_LANGUAGES, generateBMCode } from "../lib/bmgen/bm_caller.js";
import { EBM_LANGUAGES,EBM_LSP_LANGUAGES,generateEBMCode } from "../lib/bmgen/ebm_caller.js";
import { NAST_LANGUAGES,NAST_LSP_LANGUAGES,generateNASTCode } from "../lib/nast/nast_caller.js";

//import { compileCpp } from "./compiler-explorer/api";

export interface UIModel {
    getWorkerFactory(): caller.IWorkerFactory,
    getUpdateTracer(): UpdateTracer;
    getValue():string;
    setDefault():void;
    debugLog(...args :any[]):void;
    // isError: pass it when the generator said whether it failed; without it the
    // receiver has to guess from the text
    setGenerated(s :string,lang :string,isError? :boolean):void;
    getLanguageConfig(lang :Language, key :ConfigKey):any;
    mappingCode(mappingInfo :MappingInfo[],s :JobResult,lang :Language,offset :number):void;
    getExtraSources?():ExtraSourceFile[] | undefined;
}

export interface MappingInfo {
    loc :ast2ts.Loc,
    line :number,
}

const isMappingInfo = (obj :any) :obj is MappingInfo => {
    if(ast2ts.isLoc(obj.loc) && obj.line&&typeof obj.line === 'number'){
        return true;
    }
    return false;
}

const isMappingInfoArray = (obj :any) :obj is MappingInfo[] => {
    if(Array.isArray(obj)){
        for(let i = 0;i<obj.length;i++){
            if(!isMappingInfo(obj[i])){
                return false;
            }
        }
        return true;
    }
    return false;
}

const isMappingInfoStruct = (obj :any) :obj is {line_map :MappingInfo[]} => {
    if(obj&&obj.line_map&&isMappingInfoArray(obj.line_map)){
        return true;
    }
    return false;
}


// returns true if updated
const handleLanguage = async (ui :UIModel,s :JobResult,generate:(factory :caller.IWorkerFactory, id :TraceID,src :string,option :any)=>Promise<JobResult>,lang :Language,view_lang: string,option :any) => {
    if(s.stdout===undefined) throw new Error("stdout is undefined");
    const res = await generate(ui.getWorkerFactory(), s.traceID,s.stdout,option).catch((e) => {
        return e as JobResult;
    });
    if(ui.getUpdateTracer().editorAlreadyUpdated(s)) {
        return;
    }
    ui.debugLog(res);
    if(res.stdout === undefined || res.stdout === "") {
        if(res.stderr!==undefined&&res.stderr!==""){
            ui.setGenerated(res.stderr,"plaintext");
        }
        else{
            ui.setGenerated("(no output. maybe generator is crashed)","plaintext");
        }
    }
    else{
        ui.setGenerated(res.stdout,view_lang);
    }
    return;
}




const SEPARATOR= "############";

const handleCpp = async (ui :UIModel,  s :JobResult) => {
    const useMap = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_SOURCE_MAP);
    const expandInclude = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_EXPAND_INCLUDE); 
    const useError = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_USE_ERROR);
    const useRawUnion = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_USE_RAW_UNION);
    const checkOverflow = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_CHECK_OVERFLOW);
    const enumStringer = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_ENUM_STRINGER);
    const addVisit = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_ADD_VISIT);
    const useConstexpr = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_USE_CONSTEXPR);
    const compileViaAPI = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_COMPILE_VIA_API);
    const forceOptionalGetter = ui.getLanguageConfig(Language.CPP,ConfigKey.CPP_FORCE_OPTIONAL_GETTER);
    const cppOption : CppOption = {      
        use_line_map: useMap === true,
        use_error: useError === true,
        use_raw_union: useRawUnion === true,
        use_overflow_check: checkOverflow === true,
        enum_stringer: enumStringer === true,
        add_visit: addVisit === true,
        use_constexpr: useConstexpr === true,
        force_optional_getter: forceOptionalGetter === true,
    };
    let result : JobResult | undefined = undefined;
    let mappingInfo :any;
    await handleLanguage(ui,s,async(factory :caller.IWorkerFactory, id: TraceID,src :string,option :any) => {
        result = await caller.getCppCode(factory, id,src,option as CppOption);
        if(result.code === 0&&cppOption.use_line_map){
           const split = result.stdout!.split(SEPARATOR);
           result.stdout = split[0];
           mappingInfo = JSON.parse(split[1]);
        }
        if(result.code === 0&&expandInclude===true){
            const expanded = await inc.resolveInclude(result.stdout!,(url :string)=>{
                if(ui.getUpdateTracer().editorAlreadyUpdated(s)) return;
                ui.setGenerated(`maybe external server call is delayed\nfetching ${url}`,"plaintext");
            });
            result.stdout = expanded;
        }
        return result;
    },Language.CPP,"cpp",cppOption);
    // NOTE(on-keyday):
    // TypeScript may not infer that `result` will be assigned within the async function below.
    // Therefore, we explicitly cast `result` as `JobResult | undefined` to avoid type errors.
    result = result as JobResult | undefined;
    if(result&&!ui.getUpdateTracer().editorAlreadyUpdated(result)){
        if(isMappingInfoStruct(mappingInfo)) {
            ui.mappingCode(mappingInfo.line_map,s,Language.CPP,0);
        }
    }    
}

const handleGo = async (ui :UIModel, s :JobResult) => {
    const omitMustEncode = ui.getLanguageConfig(Language.GO,ConfigKey.GO_OMIT_MUST_ENCODE);
    const omitDecodeExact = ui.getLanguageConfig(Language.GO,ConfigKey.GO_OMIT_DECODE_EXACT);
    const omitVisitor = ui.getLanguageConfig(Language.GO,ConfigKey.GO_OMIT_VISITOR);
    const omitMarshalJSON = ui.getLanguageConfig(Language.GO,ConfigKey.GO_OMIT_MARSHAL_JSON);
    const goOption : GoOption ={
        omit_decode_exact: omitDecodeExact === true,
        omit_must_encode: omitMustEncode === true,
        omit_visitors: omitVisitor === true,
        omit_marshal_json: omitMarshalJSON === true,
    }
    return handleLanguage(ui,s,caller.getGoCode,Language.GO,"go",goOption);
}

const handleC = async (ui :UIModel, s :JobResult) => {
    const multiFile = ui.getLanguageConfig(Language.C,ConfigKey.C_MULTI_FILE);
    const omitError = ui.getLanguageConfig(Language.C,ConfigKey.C_OMIT_ERROR_CALLBACK);
    const useMemcpy = ui.getLanguageConfig(Language.C,ConfigKey.C_USE_MEMCPY);
    const zeroCopy = ui.getLanguageConfig(Language.C,ConfigKey.C_ZERO_COPY);
    const COption : COption = {
        multi_file: multiFile === true,
        omit_error_callback: omitError === true,
        use_memcpy: useMemcpy === true,
        zero_copy: zeroCopy === true,
    };
    return handleLanguage(ui,s,async(factory, id,src,option)=>{
        const res = await caller.getCCode(factory, id,src,option as COption);
        if(res.code === 0&&multiFile===true){
            const split = res.stdout!.split(SEPARATOR).join("\n");
            res.stdout = split;
        }
        return res;
    },Language.C,"c",COption);
}

const handleRust = async (ui :UIModel, s :JobResult) => {
    const rustOption : RustOption = {};
    return handleLanguage(ui,s,caller.getRustCode,Language.RUST,"rust",rustOption);
}

const handleTypeScript = async (ui :UIModel, s :JobResult) => {
    const isJavascript = ui.getLanguageConfig(Language.TYPESCRIPT,ConfigKey.TS_JAVASCRIPT);
    const tsOption : TSOption = {
        javascript: isJavascript === true,
    };
    return handleLanguage(ui,s,caller.getTSCode,Language.TYPESCRIPT,
       isJavascript?"javascript" : "typescript",tsOption);
}

const handleKaitaiStruct = async (ui :UIModel, s :JobResult) => {
    const option :CallOption= {};
    return handleLanguage(ui,s,caller.getKaitaiStructCode,Language.KAITAI_STRUCT,"yaml",option);
}

const handleJSONOutput = async (ui :UIModel,id :TraceID,value :string,generator:(factory :caller.IWorkerFactory, id :TraceID,srcCode :string,option:any)=>Promise<JobResult>) => {
    const extraSources = ui.getExtraSources?.();
    const s = await generator(ui.getWorkerFactory(), id,value,
    {filename: "editor.bgn", extraSources}).catch((e) => {
        return e as JobResult;
    });
    if(ui.getUpdateTracer().editorAlreadyUpdated(s)) {
        return;
    }
    if(s.stdout===undefined) throw new Error("stdout is undefined");
    ui.debugLog(s.stdout);
    ui.debugLog(s.stderr);
    const js = JSON.parse(s.stdout);
    ui.setGenerated(JSON.stringify(js,null,4),"json");
    return;
}

const handleTokenize = async (ui :UIModel, id :TraceID,value :string) => {
    return handleJSONOutput(ui,id,value,caller.getTokens);
}

const handleDebugAST = async (ui :UIModel, id :TraceID,value :string) => {
    return handleJSONOutput(ui,id,value,caller.getDebugAST);
}

const handleBinaryModule = async (ui :UIModel, s :JobResult) => {
    const printInstruction = ui.getLanguageConfig(Language.BINARY_MODULE,ConfigKey.BM_PRINT_INSTRUCTION);
    const option :BMGenOption = {
      print_instruction: printInstruction === true,
    };
    return handleLanguage(ui,s,(factory,id,src,opt) => {
        return caller.getBinaryModule(factory, id,src,opt as BMGenOption);
    },Language.BINARY_MODULE,"plaintext",option);
}

const handleExtendedBinaryModule = async (ui :UIModel, s :JobResult) => {
    const printInstruction = ui.getLanguageConfig(Language.EBM,ConfigKey.EBM_PRINT_INSTRUCTION);
    const controlFlowGraph = ui.getLanguageConfig(Language.EBM,ConfigKey.EBM_CONTROL_FLOW_GRAPH);
    const noOutput = ui.getLanguageConfig(Language.EBM,ConfigKey.EBM_NO_OUTPUT);
    const option :EBMGenOption = {
        print_instruction: printInstruction === true,
        control_flow_graph: controlFlowGraph === true,
        no_output: noOutput === true,
    };
    return handleLanguage(ui,s,(factory,id,src,opt) => {
        return caller.getEBM(factory, id,src,opt as EBMGenOption);
    },Language.EBM,"plaintext",option);
}

const handleBinaryModuleBased = async (getBase :(factory: caller.IWorkerFactory, id: TraceID, sourceCode: string, options: any) => Promise<JobResult>, ui :UIModel, s :JobResult,lang :Language,view_lang :string, generator:(factory :caller.IWorkerFactory, id :TraceID,srcCode :string,option:any)=>Promise<JobResult>,opt :any) => {
    if(s.stdout===undefined) throw new Error("stdout is undefined");
    const result = await getBase(ui.getWorkerFactory(), s.traceID,s.stdout,{print_instruction: false});
    if(ui.getUpdateTracer().editorAlreadyUpdated(s)) {
        return;
    }
    if(result.stdout === undefined || result.stdout === "") {
        if(result.stderr!==undefined&&result.stderr!==""){
            ui.setGenerated(result.stderr,"plaintext");
        }
        else{
            ui.setGenerated("(no output. maybe generator is crashed)","plaintext");
        }
        return;
    }
    return handleLanguage(ui,result,generator,lang,view_lang,opt);
}

/*
export const handleCpp2 = async (ui :UIModel, s :JobResult) => {
    const option :Cpp2Option = {};
    return handleBinaryModuleBased(ui,s,Language.CPP_2,"cpp",caller.getCpp2Code,option);
}

export const handleRust2 = async (ui :UIModel, s :JobResult) => {
    const useAsync = ui.getLanguageConfig(Language.RUST_2,ConfigKey.RUST2_USE_ASYNC);
    const useCopyOnWrite = ui.getLanguageConfig(Language.RUST_2,ConfigKey.RUST2_USE_COPY_ON_WRITE_VEC);
    const option :Rust2Option = {
        use_async: useAsync === true,
        use_copy_on_write_vec: useCopyOnWrite === true,
    };
    return handleBinaryModuleBased(ui,s,Language.RUST_2,"rust",caller.getRust2Code,option);
}
*/

const ebmSourceMapConfigKey = "source-map";

export const handleEBM = async (ui :UIModel, s :JobResult,lang :string) => {
    let mappingInfo :any = undefined;
    let gotResult : JobResult | undefined = undefined;
    await handleBinaryModuleBased(caller.getEBM, ui,s,lang as Language,(EBM_LSP_LANGUAGES as any)[lang],async (factory,id,srcCode,_) :Promise<JobResult> =>{
        let hasMappingInfo = false;
        const result = (await generateEBMCode(factory,{
            getLanguageConfig: (configLang: Language, key: string) => {
                const conf = ui.getLanguageConfig(configLang, key as ConfigKey);
                if(key === ebmSourceMapConfigKey) {
                    hasMappingInfo = conf === true;
                }
                return conf;
            }
        },id,lang,srcCode)) as JobResult;
        if(result.code === 0 && hasMappingInfo){
           const split = result.stdout!.split(SEPARATOR);
           result.stdout = split[0];
           mappingInfo = JSON.parse(split[1]);
           gotResult = result;
        }
        return result;
    },{})
    if(gotResult&&!ui.getUpdateTracer().editorAlreadyUpdated(gotResult)){
        if(isMappingInfoStruct(mappingInfo)) {
            ui.mappingCode(mappingInfo.line_map,s,lang as Language,0);
        }
    }
}

// nast reads the .bgn itself, so this runs on the editor text before (and
// instead of) src2json.
export const handleNAST = async (ui :UIModel, id :TraceID, value :string, lang :string) => {
    const res = await generateNASTCode(ui.getWorkerFactory(),ui,id,lang,value).catch((e :any) => {
        if(isJobResult(e)) {
            return e;
        }
        throw e;
    }) as JobResult;
    if(ui.getUpdateTracer().editorAlreadyUpdated(res)) {
        return;
    }
    ui.debugLog(res);
    if(res.code === 0 && res.stdout !== undefined && res.stdout !== "") {
        ui.setGenerated(res.stdout,(NAST_LSP_LANGUAGES as Record<string,string>)[lang] ?? "plaintext",false);
        return;
    }
    if(res.stderr !== undefined && res.stderr !== "") {
        ui.setGenerated(res.stderr,"plaintext",true);
        return;
    }
    ui.setGenerated(res.stdout || "(no output. maybe generator is crashed)","plaintext",true);
}

export const handleBM = async (ui :UIModel, s :JobResult,lang :string) => {
    return handleBinaryModuleBased(caller.getBinaryModule, ui,s,lang as Language,(BM_LSP_LANGUAGES as any)[lang],(factory,id,srcCode,_) :Promise<JobResult> =>{
        return generateBMCode(factory,ui,id,lang,srcCode);
    },{})
}


export const updateGenerated = async (ui :UIModel,lang :Language) => {
    const value = ui.getValue();
    const traceID = ui.getUpdateTracer().getTraceID(ui.debugLog);
    if(value === ""){
        ui.setDefault();
        return;
    }
    if(lang === Language.TOKENIZE) {
       return handleTokenize(ui,traceID,value);
    }
    if(lang === Language.JSON_DEBUG_AST) {
        return handleDebugAST(ui,traceID,value);
    }
    if(NAST_LANGUAGES.includes(lang)) {
        return handleNAST(ui,traceID,value,lang);
    }
    const extraSources = ui.getExtraSources?.();
    const s = await caller.getAST(ui.getWorkerFactory(),traceID,value,
    {filename: "editor.bgn", extraSources}).catch((e) => {
        if(isJobResult(e)) {
            return e;
        }
        throw e;
    });
    if(ui.getUpdateTracer().editorAlreadyUpdated(s,ui.debugLog)) {
        return;
    }
    if(s.err) {
        throw s.err;
    }
    if(s.stdout===undefined) throw new Error("stdout is undefined");
    ui.debugLog(s.stdout);
    ui.debugLog(s.stderr);
    const js = JSON.parse(s.stdout);
    if(ast2ts.isAstFile(js)&&js.ast){
        const ts = ast2ts.parseAST(js.ast);
        ui.debugLog(ts);
    }
    switch(lang){
        case Language.JSON_AST:
            ui.setGenerated(JSON.stringify(js,null,4),"json");
            return;
        case Language.CPP:
            return handleCpp(ui,s);
        case Language.GO:
            return handleGo(ui,s);
        case Language.C:
            return handleC(ui,s);
        case Language.RUST:
            return handleRust(ui,s);
        case Language.TYPESCRIPT:
            return handleTypeScript(ui,s);
        case Language.KAITAI_STRUCT:
            return handleKaitaiStruct(ui,s);
        case Language.BINARY_MODULE:
            return handleBinaryModule(ui,s);
        case Language.EBM:
            return handleExtendedBinaryModule(ui,s);
        //case Language.CPP_2:
        //    return handleCpp2(ui,s);
        //case Language.RUST_2:
        //    return handleRust2(ui,s);
        default: // for additional languages
            if(BM_LANGUAGES.includes(lang)){
                return handleBM(ui,s,lang);
            }
            if(EBM_LANGUAGES.includes(lang)){
                return handleEBM(ui,s,lang);
            }
            throw new Error(`invalid language ${lang}`);
    }
}
