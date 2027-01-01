# Driver of the cross language test for ebm2ruby. See ../README.md for the protocol.
require 'json'
require 'stringio'

ANONYMOUS = /\Atmp\d+\z/
SKIPPED = %i[encode decode initialize].freeze

# A BgnError, a RuntimeError (from `raise "..."`) and an EOFError come from an explicit check in the
# generated code. Any other exception (NoMethodError, TypeError, SystemStackError...) is a crash.
def crash?(e)
  !((defined?(BgnError) && e.is_a?(BgnError)) || e.instance_of?(RuntimeError) || e.is_a?(EOFError))
end

def struct?(x)
  !(x.nil? || x.is_a?(Integer) || x.is_a?(Float) || x.is_a?(String) || x.is_a?(Array) ||
    x == true || x == false)
end

def dump(v)
  case v
  when nil
    nil
  when true
    1
  when false
    0
  when Integer
    v
  when Float
    v.nan? ? "f:nan" : "f:" + [v].pack("G").unpack1("H*")
  when String
    v.bytes
  when Array
    v.map { |x| dump(x) }
  else
    out = {}
    members(v, out)
    out
  end
end

# The instance variables of v. An anonymous one (tmpN) that holds a struct belongs to v:
# it is the storage of a union or of packed bit fields. A key that starts with "?" comes
# from a getter, which exists for a packed bit field but also for a member of a union,
# where it gives nil when the member is absent.
def members(v, out)
  v.instance_variables.each do |iv|
    name = iv.to_s.delete_prefix("@")
    x = v.instance_variable_get(iv)
    next if x.nil?
    if ANONYMOUS.match?(name)
      if struct?(x)
        members(x, out)
      elsif x.is_a?(Array)
        out[name] = dump(x)
      end
      next
    end
    out[name] = dump(x)
  end
  cls = v.class
  cls.public_instance_methods(false).each do |m|
    s = m.to_s
    next if SKIPPED.include?(m) || s.end_with?("=", "?", "!") || s.end_with?("_impl")
    next if cls.public_method_defined?("#{s}=")  # a reader of attr_accessor
    next if cls.instance_method(m).arity != 0
    # The storage gave it already, and run.py takes that one. To write both would double the output for
    # each level of a format that holds itself.
    next if out.key?(s)
    begin
      x = v.public_send(m)
    rescue StandardError
      next  # a getter of a member that is not there
    end
    d = dump(x)
    out["?" + s] = d unless d.nil?
  end
end

def message(e)
  "#{e.class.name}: #{e.message}".scrub
end

# --reuse: one object for all inputs of a format
REUSED = ENV.key?("EBM_CROSS_REUSE") ? {} : nil

def run(cls, data)
  res = {}
  input = StringIO.new(data)
  target = nil
  begin
    target = REUSED ? (REUSED[cls] ||= cls.new) : cls.new
    target.decode(input)
  rescue Exception => e # rubocop:disable Lint/RescueException -- SystemStackError is a crash to report
    return { "s" => "decode", "e" => message(e), "c" => crash?(e) }
  end
  res["n"] = input.pos
  begin
    res["v"] = dump(target)
  rescue Exception => e # rubocop:disable Lint/RescueException
    return res.merge("s" => "dump", "e" => message(e), "c" => true)
  end
  output = StringIO.new("".b)
  begin
    target.encode(output)
  rescue Exception => e # rubocop:disable Lint/RescueException
    return res.merge("s" => "encode", "e" => message(e), "c" => crash?(e))
  end
  res.merge("s" => "ok", "o" => output.string.unpack1("H*"))
end

generated, cases, start = ARGV[0], ARGV[1], Integer(ARGV[2])
load generated
# a format named like a class of Ruby (String, Set, Integer, ...) has another name in the generated code
info = File.join(File.dirname(generated), "test_info.json")
names = File.exist?(info) ? (JSON.parse(File.read(info))["type_names"] || {}) : {}
$stdout.sync = true
classes = {}
File.foreach(cases).with_index do |line, i|
  next if i < start
  fmt, hexa = line.chomp.split("\t", 2)
  hexa ||= ""
  cls = (classes[fmt] ||= Object.const_get(fmt.split(".").map { |part| names.fetch(part, part) }.join("::")))
  res = run(cls, [hexa].pack("H*"))
  res["i"] = i
  puts JSON.generate(res)
end
