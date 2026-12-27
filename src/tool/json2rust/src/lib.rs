pub mod generator;
use ast2rust::ast;
use serde::Deserialize;
use wasm_bindgen::prelude::wasm_bindgen;

#[wasm_bindgen]
pub fn json2rust(input: &str) -> String {
    let mut deserializer = serde_json::Deserializer::from_str(input);
    let file = ast::AstFile::deserialize(&mut deserializer);
    if let Err(e) = file {
        return format!("error: {:?}", e);
    }
    let file = file.unwrap();
    let file_ast = file.ast.unwrap();
    if let Err(e) = ast2rust::refuse_bit_cast(&file_ast) {
        return format!("error: {}", e);
    }
    let prog = ast::parse_ast(file_ast);
    if let Err(e) = prog {
        return format!("error: {:?}", e);
    }
    let mut gen = generator::Generator::new(Vec::new());
    let prog = prog.unwrap();
    let b = gen.write_program(prog);
    if let Err(e) = b {
        return format!("error: {:?}", e);
    }
    let w = gen.get_mut_writer();
    String::from_utf8(w.clone()).unwrap()
}
