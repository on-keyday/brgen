// Writes every name in a program: it builds only while the names are the ones of names.bgn.
#[allow(warnings)]
mod names {
    include!(env!("NAMES_RS"));
}
use names::*;

fn main() {
    let left = Left { a: 7, ..Default::default() };
    let right = Right { a: 1, b: 2, ..Default::default() };

    let mut one = One { kind: 1, ..Default::default() };
    let part: OneFirstPart = OneFirstPart::V0(left.clone());
    one.set_first_part(part.clone()).unwrap();
    // the other fields of the same type: another name for the same enum
    let same: OneSecondPart = part;
    one.set_secondPart(same.clone()).unwrap();
    assert_eq!(one.encode_to_vec().unwrap(), [1, 7, 7]);
    let mut two = Two { kind: 1, ..Default::default() };
    let of_two: TwoType = same;
    two.set_type(of_two).unwrap();
    assert_eq!(two.encode_to_vec().unwrap(), [1, 7]);

    // TakenBody is the format, TakenBodyValue the enum
    let mut taken = Taken { kind: 1, ..Default::default() };
    taken.set_body(TakenBodyValue::V0(TakenBody { a: 9, ..Default::default() })).unwrap();
    assert_eq!(taken.encode_to_vec().unwrap(), [1, 9]);

    let mut nested = Nested { kind: 4, ..Default::default() };
    let value: NestedData = match nested.data() {
        None => {
            let (decoded, _) = Nested::decode_slice(&[4, 0, 1, 0, 2]).unwrap();
            decoded.data().unwrap()
        }
        Some(value) => value,
    };
    nested.set_data(value).unwrap();
    assert_eq!(nested.encode_to_vec().unwrap(), [4, 0, 1, 0, 2]);
    let _ = right;
    println!("ok");
}
