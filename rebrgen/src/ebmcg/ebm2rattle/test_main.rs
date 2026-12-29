// The program that tests a generated file: TYPE_NAME is the format, `test_runner` the file.
// Both rustc and Rattle compile it (unictest.py), so it uses only what both have.
type Target = test_runner::TYPE_NAME;

fn decode(data: &[u8]) -> Result<Target, test_runner::Error> {
    let mut target = Target::default();
    let mut offset: usize = 0;
    target.decode(data, &mut offset)?;
    Ok(target)
}

fn round_trip(args: &[String], data: &[u8]) {
    let mut target = match decode(data) {
        Ok(target) => target,
        Err(e) => {
            eprintln!("Decode error: {:?}", e);
            std::process::exit(10);
        }
    };
    let output = match target.encode_to_vec() {
        Ok(output) => output,
        Err(e) => {
            eprintln!("Encode error: {:?}", e);
            std::process::exit(20);
        }
    };
    std::fs::write(&args[2], &output).unwrap();
    // What an earlier decode left in the object must not be seen after the next one, also when
    // the earlier one failed.
    for len in [data.len() / 2, data.len()] {
        let result = target.decode(&data[..len], &mut 0usize);
        if let (Err(e), true) = (result, len == data.len()) {
            eprintln!("Error of a second decode into the same object: {:?}", e);
            std::process::exit(30);
        }
    }
    if target.encode_to_vec().ok().as_ref() != Some(&output) {
        eprintln!("A second decode into the same object gives another value: {:02x?}", target.encode_to_vec());
        std::process::exit(30);
    }
}

// Wrong inputs end in an error: no decode and no encode after it may panic, since a panic aborts.
// With --trace each input is named before it is tried: the last one is the one that panics.
fn try_input(trace: bool, name: String, data: &[u8], offset: usize) {
    if trace {
        eprintln!("wrong input: {}", name);
    }
    let mut target = Target::default();
    let mut offset = offset;
    let _ = target.decode(data, &mut offset);
    let _ = target.encode_to_vec();
    if let Ok(mut value) = Target::decode_exact(data) {
        let _ = value.encode_to_vec();
    }
}

fn wrong_inputs(data: &[u8], trace: bool) {
    let mut count = 0;
    // at most 256 positions, and fewer in a big file: each one decodes it again, 9 times in all
    let positions = (8_000_000 / (data.len() + 1)).clamp(4, 256);
    let step = data.len() / positions + 1;
    for len in (0..data.len()).step_by(step) {
        try_input(trace, format!("the first {} bytes", len), &data[..len], 0);
        count += 1;
    }
    for offset in [1, data.len(), data.len() + 1, usize::MAX] {
        try_input(trace, format!("offset {}", offset), data, offset);
        count += 1;
    }
    let mut changed = data.to_vec();
    for at in (0..data.len()).step_by(step) {
        for value in [0, 1, 0x7f, 0x80, 0xff, data[at].wrapping_add(1), data[at].wrapping_sub(1), data[at] ^ 0x10] {
            changed[at] = value;
            try_input(trace, format!("byte {} is {:#x}", at, value), &changed, 0);
            count += 1;
        }
        changed[at] = data[at];
    }
    for value in [0, 0x55, 0xff] {
        try_input(trace, format!("64 bytes {:#x}", value), &[value; 64], 0);
        count += 1;
    }
    println!("wrong inputs: {} tried", count);
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let data = std::fs::read(&args[1]).unwrap();
    if args.iter().any(|a| a == "--wrong-inputs") {
        wrong_inputs(&data, args.iter().any(|a| a == "--trace"));
        return;
    }
    // ACCESSOR_BRANCH
    round_trip(&args, &data);
}

