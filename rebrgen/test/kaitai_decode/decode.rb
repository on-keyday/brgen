# Decodes inputs with the Ruby that ksc made from a .ksy. Started by run.py with the job files
# as arguments. Prints one JSON array for each input: [id, name, error or null, value or null].
require 'json'
require 'kaitai/struct/struct'

def norm(name) = name.downcase.gsub(/[^a-z0-9]/, '')

def plain(value, types, enums)
  case value
  when Kaitai::Struct::Struct
    t = types[norm(value.class.name.split('::')[-1])]
    names = (t['seq'] || []).map { |a| a['id'] }.compact + (t['instances'] || {}).keys
    names.to_h { |n| [n, plain(value.send(n), types, enums)] }
  when String then value.bytes
  when Array then value.map { |v| plain(v, types, enums) }
  when Float then value.nan? ? 'nan' : value
  when Symbol then enums.fetch(value)
  when Integer then value.to_s
  when nil, true, false then value
  else raise "a value of #{value.class}"
  end
end

ARGV.each do |path|
  job = JSON.parse(File.read(path))
  load File.join(job['ksy_dir'], 'ruby', "#{job['id']}.rb")
  reader = Object.const_get(job['class'])
  types = job['types'].to_h { |k, v| [norm(k), v] }
  # ksc makes `I__NAME = {:name_member => 1}` for an enum
  enums = reader.constants.grep(/^I__/).flat_map { |n| reader.const_get(n).map { |s, v| [s, v.to_s] } }.to_h
  job['inputs'].each do |item|
    data = File.binread(item['file'])
    begin
      puts JSON.dump([job['id'], item['name'], nil, plain(reader.new(Kaitai::Struct::Stream.new(data), nil, nil, *job['params']), types, enums)])
    rescue StandardError, SystemStackError => e
      puts JSON.dump([job['id'], item['name'], "#{e.class} #{e.message}"[0, 160], nil])
    end
  end
end
